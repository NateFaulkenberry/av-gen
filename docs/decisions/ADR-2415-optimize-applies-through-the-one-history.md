# ADR-2415: Optimize applies through the operator's Session, and its undo is the one history

- Status: Accepted (2026-12-07), ui/114-f3-perform-chrome (Studio UI overhaul plan Phase F, piece F-9).
- Builds on ADR-2397 (the `live` block is one of the blocks the edit capture measures), ADR-1106 (performance tools for
  agents) and ADR-2268 (the operator session).
- Code: `app/live_performance_host.cpp` (`onApplyOptimization`), `ui/live_performance_panel.cpp`, `ui/control_panel.hpp`.
- Tests: `tests/unit/test_project_patch.cpp` ("F-9: Optimize's Apply ... undoes and redoes through the one history").

## Context

The Optimize review's Apply wrote the project's `live.overrides` straight into the engine and kept the previous
`LiveProjectSettings` in `Application::optimizationUndo_`, with its own "Undo optimization" button. That undo was a second
history: it knew nothing of the edit history, was cleared when a project loaded, and was undone by the wrong person if an
agent or the person had edited the live block since.

ADR-2397 made the project's `live` block one of the measured blocks (`patchableProjectBlocks()`: `live`, `feeds`,
`assets.stems`, `assets.audio`, ...; `EditCapture::capturedProjectBlocks()` reads it), and its text names this: "Optimize's
`performance.set_live_quality {applyLevers}` writes `live`, so through the Session it is one undo entry (unblocks F-9)".
The check this piece started with: the table does cover `live`, and a test already round-trips a `live` write through the
capture. What was missing was the Session call and a test of the tool itself.

## Decision

1. **Apply is a Session call.** `onApplyOptimization` calls `performance.set_live_quality {applyLevers: [...]}` on the
   operator's client (inline). The Session's history sink records one entry over the `live` block, so Edit > Undo and Redo
   take it back and forward like any edit, whoever made the edits around it.
2. **`optimizationUndo_` is deleted**, with `ControlPanel::onUndoOptimization`, `canUndoOptimization` and the panel's
   "Undo optimization" button. The status line says "choose Undo in the Edit menu to put them back". No shim.
3. **Refusals are said.** The tool is `LiveTier::Never` (ADR-2406): during a show the call is refused, and the panel's status
   line says "Nothing changed: <the reason>".
4. **Proof.** A test applies two levers through `performance.set_live_quality`, captures the edit, undoes it (the
   overrides are gone) and redoes it (the same ceilings return).

## Consequences

The Optimize undo is no longer cleared by opening another project, because it is no longer a thing apart: the history
itself is cleared on a project change, as for every edit (ADR-1106's concern, that an undo from the old project must not
write into the new one, is met by that).
