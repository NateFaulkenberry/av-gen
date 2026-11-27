# ADR-2280: The assistant's history is reset when another project opens

- Status: Accepted (2026-11-27), ui/114-create (Studio UI overhaul, Phase B, A2; plan section 7.2, A2 report 2.3)
- Code: `ui/workspace/create_logic.cpp` (`CreateModel::update`)
- Tests: `tests/unit/test_create_logic.cpp` ("Create end to end")

## Context

Opening another project cleared the edit history but never the control plane's task list, so the previous project's
tasks stayed on screen with undo buttons that could no longer work.

## Decision

`CreateModel::update` runs every frame, whichever workspace shows. When the store's project generation moves:

1. The first project of the run is adopted together with any task that ran before it was known (a command-line
   `--ai-script` runs before the first frame).
2. Every later move first writes the old project's last records to its journal, then calls
   `ControlPlane::clearHistory()` (finished tasks go; a running one stays with the plane), reads the new project's
   journal and rebuilds the rail from it.
3. A task still running when its project closed is never adopted by the next project; its outcome is written to its
   own project's journal when it ends.
4. The view clears its panel-local state: the selection, the draft, Steps.

## Consequences

- The legacy AI panel in Advanced shows the same cleared history.
- A running task that opens another project itself is recorded in the project it started in.
