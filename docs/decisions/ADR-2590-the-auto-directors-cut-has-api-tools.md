# ADR-2590: the Auto-director's cut has API tools: camera.direct, camera.direct_disable, camera.direct_resume, camera.direct_discard

- Status: Accepted (2026-12-12), eng/113-d6-camera-direct
- Builds on ADR-2480 (the camera tools), ADR-2482 (Re-cut is Enable; the Camera menu's Discard), ADR-582 (a parked cut), ADR-2391
  (decisions, and the confirmation the runner asks before a destructive tool a rollback cannot undo), ADR-2397 (the project blocks
  the edit capture measures), ADR-2405 (the actor), ADR-2411 (the show tiers), ADR-2150 (the catalogue and `since`).
- Code: `src/ai/engine_tools.cpp` (`registerDirectorCutTools`), `src/ai/tool_context.hpp` (`DirectorSeam`), `src/api/session.{hpp,cpp}`
  (`LocalHost::setDirectorSeam`), `src/ai/tool_api.{hpp,cpp}` and `src/ai/tool_runner.cpp` (`confirmation`), `src/app/camera_director.{hpp,cpp}` (`directFromHeroes`), `src/app/application.cpp`,
  `src/app/engine_project.cpp` and `src/app/edit_capture.cpp` (the `parkedDirector` block).
- Tests: `tests/unit/test_api_camera_direct.cpp`, `tests/unit/test_project_patch.cpp`, `tests/unit/test_api_live_policy.cpp`.

## Context

Owner decision D6 (G-9): "yes, later". The Camera menu has Enable Auto-director, Disable, Resume and Discard Director's Cut...
and Direction has a Re-cut button, which is Enable. Claude could read the cut (`camera.get` `director`) and change the settings
(`document.patch /autoDirector`, which never re-cuts) but could not make, set aside, bring back or delete a cut.

## Decision

Four tools, named for the menu's four actions. None takes a node to aim at, and none has an argument: the settings are the
project's `autoDirector` block and the heroes are the scene's.

| Tool | The menu's | Does | Refuses when |
|---|---|---|---|
| `camera.direct` | Enable Auto-director, Re-cut | `directFromHeroes`: cuts the film from the heroes with the project's settings, replacing the director's earlier cut, and takes up the claim so it re-cuts on starring | no scene, no heroes, or (outside Song mode) no analysed track |
| `camera.direct_disable` | Disable Auto-director | `releaseDirectedCamera`: parks the cut; the focus schedule stays | the director is not steering |
| `camera.direct_resume` | Resume Director | `resumeDirectedCamera`: the parked cut back exactly, no re-cut | nothing is parked, the camera has keys of its own |
| `camera.direct_discard` | Discard Director's Cut... | `discardDirectorsCut`: deletes the parked cut, else the steering one, and the shot spans | there is no cut |

Each result is the cut's state after the call (`cut`: steering, parked, hasCut, stale, mode, shots, summary; `director` is
`camera.get`'s block) and what the call did (`tracks`, `parkedTracks`, `removed`). `stale` is how a client learns that a settings
patch needs a re-cut (D1, option B): `camera.direct` is that re-cut.

- **One body.** The Camera menu, the Re-cut button and `camera.direct` call the same `directFromHeroes`; `Application` no longer has
  its own copy of the hero lookup. The tools act on the host's own `DirectorState` through `DirectorSeam`: Studio installs the
  state its menu acts on (and the heroes of a generated world, which only its World panel holds, and a hook that resets the
  renderer's history); a host with none (`avgen serve`, a test) acts on a state of its own, so the tools work wherever there is a
  scene. The state's settings are read from the saved `autoDirector` block before every call, so a patch is never missed.
- **Undo.** All four are `undoable` and run in the call's transaction, so each is one history entry (Cmd+Z, or a rollback of an
  enclosing transaction). The Camera menu's own versions push no history entry; the tools' are stricter. For an undo to be exact,
  the parked half of a cut had to be in what the edit capture measures: **`parkedDirector` is now a project block**
  (`document.patch`, `projectBlock`, the capture, the rollback), the thirteenth. Without it, undoing a Disable put the tracks back
  and left the parked copy beside them. One thing an undo does not bring back: the session's record of which settings the cut was
  made with, so `stale` reads false after undoing a Discard (as for a cut loaded from a file).
- **Discard asks.** It is `destructive`, and a new annotation, `confirmation`, says why the person is asked even though Undo
  restores it: "It deletes the director's cut, and Resume cannot bring it back: Enable makes a new cut, but not the same one." The
  runner (ADR-2391) asks for a destructive tool that is not undoable, and now also for one that carries a `confirmation`: the
  person sees a yes/no card ("Art agent asks"), No is the default, and a No refuses the call with `PERMISSION_DENIED` "do not retry
  it". `confirmation` is published in the catalogue only where set. A client that is not an attached agent (a script over `avgen
  serve`) has no card, as for every destructive tool.
- **Shows.** All four are `LiveShow::Never` ("it changes the camera the audience is watching"): refused with `BUSY` for any client
  but Studio's own operator session, exactly as `sequencer.move_key` is.
- **Attribution.** Each call notes `camera/director` and every camera target the cut writes, so the transaction's call log names
  the agent (`actor`) and `affected.attribution` has no unnamed call.
- **Catalogue.** Four additive tools, `since` 4 (the level they appeared at), each with an output schema, and one additive annotation
  (`confirmation`). Additive, so the API level stays 4.
  `scene-authoring` skill lists them.

## Alternatives considered

One tool with an `action` argument: Discard needs its own annotations (destructive, asked first), and the catalogue publishes
annotations per tool. An `ifConfirmed` argument on Discard: an argument the model fills in is not the person's answer (ADR-2391).
Leaving the parked half out of the undo: an undo of Disable would have left a cut that is both steering and parked.

## Consequences

Claude can make a cut, re-cut after a settings change, hand the camera back, bring it back and, only when the person agrees,
delete it. `parkedDirector` is patchable by `document.patch` like the other blocks it sits beside.

## Revisit triggers

If the Camera menu's own commands become undoable, they should use the same capture. If a tool needs the cut's settings record
across an undo, `stale` needs it in the project instead of the session.
