# ADR-2272: Studio's project flows are pure state machines behind one port

- Status: Accepted (2026-11-27), ui/114-project (Studio UI overhaul, Phase B, specialist A1; plan `114-studio-ui-overhaul/03-phase-a/PHASE-A-PLAN.md`)
- Code: `ui/studio/project_flows.*`, `ui/studio/tool_outcome.hpp`; `ui/unsaved_changes.hpp` (`CloseIntent::CloseProject`)

## Context

Plan section 5.1 and A1 section 4.1 (J1, J5) define New project at a path, Open, Close, Start from an example, Example
in place with a first-save prompt, and the Open-failed sheet. Each is several Session calls with questions in between
(unsaved changes, an existing folder), and answers arrive on later frames.

## Decision

1. A flow never calls anything. Each event (start, a call's outcome, the person's answer) returns the next
   `FlowStep`: Call (a Session tool and its arguments), Ask (a question and its choices), Done, Failed (a sheet: kind,
   title, the engine's error with its recovery, the path, `previousLost`) or Cancelled (with
   `chooseAnotherName` to return to the sheet).
2. `FlowRunner` drives one flow at a time over a `ProjectPort` (call, ask, finished). Answers that arrive after a
   flow ended are dropped. In Studio the port binds to the operator session's `SessionClient` and the shell's sheets.
3. The close gate is `ui::UnsavedChangesGate` (ADR-440): Save, Don't save, Cancel; a failed save abandons the flow.
4. New project is `<location>/<Name>/<Name>.json`, with `project.create {scene: "empty"}`, then the optional music
   (a refused import leaves the project made, with a notice). From an example is `project.open`, then
   `project.save_as` into the new folder. "Describe it now" hands the description to Create. The name is checked, and
   an existing folder is refused before anything is replaced, offering "Open it" when a project is there.
5. Save asks on every in-place save of an example, and never remembers the answer (Save a copy is the default; the
   coordinator's ruling on the ExampleInPlace grant, 2026-11-27). It offers a copy when the folder cannot be written. Save As goes into a new project folder. Check is `project.validate {path}`.
6. Landing: a new project lands in Create (Edit when manual-only); returning from Perform lands where the person was;
   otherwise the project's last workspace, defaulting to Overview; a remembered Create in manual-only mode is Overview.
7. With API level 3 (a separate commit): `ifDirty` ("discard" only after Don't save) and `ifExists: "refuse"` on
   every lifecycle call, Close is `project.close`, and the engine's CONFLICT on the new file is the same question.
   Until then Close is the host's own reset of the session.

## Consequences

- Every lifecycle effect is one Session call on the operator session, decided in one place, and tested without a
  window.
- On main, `project.save_as` is not self-contained (it writes only the project file), so Start from an example needs
  level 3 to produce a project that does not depend on the repository's example.

## Revisit triggers

- U-IA-2 (`project.create {from}`), which would make Start from an example one call.

## Amendment (Phase B step 2): the flows bound to the operator session

- Code: `ui/studio/project_controller.*`; `Application::initProjectExperience`; File > New in `app/application.cpp`

1. `ProjectController` is the flows' port. A Call is `SessionClient::call(id, args, {.onDone})` on the operator
   session, its `api::CallResult` converted to a `CallOutcome` with the wire error code. A question waits in
   `pendingAsk()` until a sheet answers it. Every continuation holds a weak token. Tool names are generated ids
   (ADR-2261), never strings.
2. At the end of a flow: Recent records the open (`RecentFiles::opened`); the host's `becameCurrent` hook does what a
   project that became current needs in Studio (render settings, outputs, title, the dirty-attribution window); the
   landing rule sets the workspace; a failure is a sheet and a notification. Before `project.save` and
   `project.save_as` the host writes its outputs into the engine (`beforeWrite`).
3. A project made current outside the controller (the legacy menus, `--project`, the assistant) lands by the same
   rule; the assistant's opens and closes are notices that name it. The controller remembers the workspace each
   project is left in and reads `project.get_state` once per revision for Overview.
4. File > New opens the New-project sheet: a project at a path, never untitled work (plan Q-N2, D5). The default
   projects folder is the operator session's write root; it is made on the first create in it.
5. Starting a project from an example is offered only once `project.save_as` is self-contained (API level 3):
   `kStartFromExampleAvailable` is false on this level, and the surfaces say why.
