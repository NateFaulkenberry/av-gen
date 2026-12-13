# ADR-2660: there is no default projects folder; New Project asks where

Status: accepted

## Context

The owner, 2026-12-13: "let's remove this concept of having a default path where projects are stored as well. when I create a new project I wanna be able to specify project name and where it should reside anywhere on my desk."

Studio had one: `~/Documents/AV Gen`, or the folder chosen in Settings > General > Projects (`studio.projectsLocation`, ADR-2276). The operator session's only write root besides the open project was that default folder, so a folder chosen in Settings could not even be written to ("In this build Studio can create projects only in the default folder"). The assistant's session had a second fixed root, `<preferences>/projects`, where a bare-name `project.create` landed.

## Decision

- New Project asks for a **Name** and a **Location**. The location is chosen with the native folder chooser (`Window::chooseFolderDialog`, now able to start in a folder); the field is read-only and Create stays disabled ("Choose where the project goes") until one is chosen. Save As and Save a Copy ask the same way.
- The field starts in the folder that holds the most recently opened project's folder (`ProjectController::suggestedLocation`, derived from Recent; examples skipped; nothing if that folder is gone), the way a macOS save panel starts where you last were. It is not a setting and nothing is created there unless the person presses Create.
- The chosen folder is granted to the person's session (ADR-2662) when Create, Save or Save the Copy is pressed.
- Removed: `defaultProjectsLocation`, `session::defaultProjectsFolder`, `kDefaultProjectsFolderName`, `OperatorRoots::projectsFolder`, `ProjectSettings::projectsLocation`, `HomeOptions::projectsLocation`, the Settings > General > Projects row and its hooks, and `AppSettings::Studio::projectsLocation`. An older settings file with `studio.projectsLocation` still loads; the key is ignored and not written back (no shim, ADR-441).
- The assistant's `<preferences>/projects` write root is removed. It works in the open project (the `openProjectFolder` rule); a bare-name `project.create` from it is refused with what to pass instead (`api::noRootsRefusal`). Nothing in Studio's flows had the assistant create a project.
- The demo driver's journey names its own location: `AVGEN_DEMO_PROJECTS`, else `<run output>/projects`.
- Tests that need a writable folder name it in `OperatorRoots::granted` (folders already chosen), which is how the session is built for a scripted run.

## Consequences

Home's first-run text says the person chooses where each project lives. `project.list` on the person's session lists only granted folders (Studio does not call it). A test asserts that a settings file with the old key loads and drops it.
