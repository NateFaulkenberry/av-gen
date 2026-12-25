# ADR-3242: Every edit that says it can be undone is undone

Status: accepted. Extends ADR-092, ADR-752, ADR-2397 and ADR-3276.

## Context

A tool's edit becomes one undo step by comparison: what the project was before it, what it is after (ADR-752). The
comparison was a list of domains, and the scene file had grown past it. A deleted node was named and could not come
back. The crowd, the navigation settings, the water, the fields and most of the scene file's keys were not compared at all,
so an edit of them pushed no step, and the person's next undo took back something older. Others pushed a step that put
back only part. Every one of these tools said in its contract that it can be undone.

## Decision

- **A sweep decides, not a list.** `test_every_edit_undoes.cpp` makes one real edit with every tool whose contract says
  undoable and with `document.patch` on every block of the scene and the project. It expects one step, an undo that gives
  back the saved document and what the engine made of it, and a redo that gives the edit. A tool or a block with no
  case fails the test.
- **The scene file is compared whole.** `ui::SceneChange` holds the keys that differ and the nodes whose contents do,
  before and after. Parameter values are taken out of the comparison first, since each has its own record. A key added to
  the scene format later is covered without a line here.
- **A deleted node comes back from its document**, at its place in the list, with its parameters' values. A model is named
  by its file, never copied. What pointed at it goes by its name and finds it again: children, tracks, routes, groups, contact
  rules, lights, characters and the cameras that follow it.
- **What writes values only is measured by its values.** The parameter tools, `environment.set` and the node transform and
  visibility tools name the parameters they set, and their rollback point and step hold those alone (ADR-2409), whatever the
  size of the scene.
- **No heavier than the edit.** Nodes, the crowd, the fields and the heroes are put back while the scene runs. The other keys
  need the scene to be read again, which is what the edit itself did.
- **Nothing else moves.** Around a structural step every parameter keeps its value and every route the state it runs in.
  The playhead, the view and the selection stay.
- **Authored values only.** Both sides of every step, a slider's included, are read as the author set them (ADR-3276), so an undo
  while the piece plays cannot put a moment of it into the project.
- **What a save writes stays what it was.** A parameter registered since the document opened is given its origin (ADR-2132)
  before an edit that may register it again; without it a value somebody had set would read as the default and leave the project.
- **A reference to a missing file can come back.** An undo puts a stem's or a song's reference back as the document had it,
  although an edit may not name a file that is not there.
- The person's own direct edits (Add node, Delete, wind body, deformers, the World Builder) are measured the same way
  and are steps of the same history. Locking stays what it was: how somebody works, not a step.

## Consequences

- A structural edit writes the scene to a document once more at each end. A slider drag does not: it still
  measures only the values it names.
- After the scene was read again, by a patch, an undo or a redo, the next frame replays the characters to the playhead as a
  scrub does. The signals run on. That replay costs what a scrub there costs.
- A background colour is changed where the scene stands (`Composition::takeInPlace`). Other keys can join it there.
- Crowd settings chosen in a scene where nobody walks yet are written with the scene; they were dropped, so a save lost
  them and an undo had no step.
- `nav.build` and `project.create_snapshot` leave nothing to undo, so they are not undoable and say so. Building the mesh still
  counts as an edit for permissions: only who may change the project may run it.
- An effect's timing keeps the number its author wrote while its parameter still holds it to a float.
- A terrain's ground settings (`groundGlow`, its colour, scale and coverage, `groundMottle`) are written with the scene. They
  were read and never written, so a saved generated world lost its ground glow.
- The timeline is compared unbound on both sides. Bound against unbound, every edit in some projects recorded the whole timeline.
- What replaces the whole project (opening one, a new scene) is not a step; it clears the history, as before.
