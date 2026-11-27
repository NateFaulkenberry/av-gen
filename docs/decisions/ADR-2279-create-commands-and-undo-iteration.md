# ADR-2279: Create's actions are commands, and Undo iteration is the one Cmd+Z

- Status: Accepted (2026-11-27), ui/114-create (Studio UI overhaul, Phase B, A2; plan section 5.2, ADR-752)
- Code: `ui/workspace/create_workspace.cpp` (`registerCommands`, `drawComposer`), `ui/workspace/create_logic.cpp`
  (`sendGate`, `stopGate`, `undoIterationGate`)
- Tests: `tests/unit/test_create_logic.cpp`

## Decision

- `create.send` (Cmd+Return, Text scope), `create.stop` (live-safe), `create.undo_iteration` and `create.toggle_steps`
  are registered in the command registry. The buttons, the palette and the key all run the command, so they answer
  with the same gate and the same reason.
- The application's key dispatch leaves a focused text field alone, so the composer resolves Cmd+Enter through the
  registry itself with the text field's focus; the command it runs is the one the palette lists.
- **Undo iteration runs the registry's Edit > Undo.** It is offered only while `taskUndoState` says the iteration's
  edit is the newest on the one history, so it is exactly one Cmd+Z, and Cmd+Z does the same thing. After later
  edits it says so and points at Edit > Undo; an iteration rebuilt from the journal says its undo belonged to the run
  that made it.
- The Send gate answers in order: no assistant (hidden), no provider, no project, an iteration running (busy; the
  draft is kept), no text.

## Consequences

- The commands have no menu of their own; they are in Go to Anything under "Create".
