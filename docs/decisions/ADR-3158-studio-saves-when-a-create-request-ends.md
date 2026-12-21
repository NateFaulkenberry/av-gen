# ADR-3158: Studio saves the project when a Create request ends

Status: accepted. Builds on ADR-3156 (the project is unsaved from the first change) and ADR-3157 (the orchestrator may save).

## Context

A Create request can change a project a great deal, and until it was saved the changes lived only in memory. With the unsaved
flag right (ADR-3156) a close asks, but a crash, a power cut or a forgotten quit still loses a request's work, and the person
should not have to remember Cmd+S after every request.

## Decision

When the Create request that was running ends (it completed, the person stopped it, or it failed), and the open project has a
file and unsaved changes, Studio saves it: `Application::serviceIterationAutosave` notices the end of the current task and
asks `ProjectController::autosave`, which starts the same Save flow Cmd+S does (`project.save` on the operator session, with
Studio's own state written into the engine first), so the status bar shows the same brief "Saved" notification.

- Never a question or a dialog. `autosave` is not offered where Save would ask: a project that is an example (Save asks
  where to keep a copy), one whose folder Studio may not write (Save a copy), and a session with no project file (nothing to save
  to; it is never dirty, and a project that has no file keeps whatever marker it has). In those cases nothing is written and
  the project stays unsaved.
- Never during a request: the check sees a running task and does nothing, and a request that starts again before the save
  has begun cancels it. Never while a show is live (`project.save` is one of the tools a show holds): it waits, and saves
  when the show ends if the project is still unsaved.
- It waits, a frame at a time, while another project flow runs (an open, a close) or the store's flag has not yet caught up with
  the engine's. A project that is not unsaved when it asks is left alone, so a request that changed nothing writes nothing.
- The undo history is the person's and a save does not touch it: after the save, Undo still takes the request back, and the
  project is then unsaved again (it differs from the file).
- It saves what is unsaved, the person's own earlier edits included: a Save is a Save.

## Tests

`tests/unit/test_studio_project_controller.cpp` (`[autosave]`: it writes the project's file once something is unsaved and the
history survives; it never asks or writes for an example or with no project; it waits for a show and saves after it);
Studio E2E `project.autosave-after-iteration` (the engine agent edits during a Create request: when it ends the file on disk has
the edit, the project is not unsaved, no question, problem sheet or file dialog came up, and Edit > Undo takes the request back
and leaves the project unsaved) and `project.agent-edits-unsaved` (unsaved while the request still runs).
