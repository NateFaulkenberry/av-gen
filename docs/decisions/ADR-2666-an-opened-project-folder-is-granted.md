# ADR-2666: The folder of a project the person opens is granted to their session

Status: accepted (2026-12-13)

## Context

ADR-2660 removed the default projects folder. That folder had also been how the person's session could read
projects at all: the operator session's read roots are the examples, the shipped assets, Desktop and Downloads.
ADR-2662 granted the folder the person chose in New Project and Save As, but nothing granted the folder of a project
the person *opened*. Opening `~/Documents/AV Gen/Neon Dreams/Neon Dreams.json` with Open... failed with
"is not inside a folder this session may read" (PERMISSION_DENIED), and so did Recent and "Check This Project".

## Decision

`ProjectController::open` and `ProjectController::check` grant the project file's folder through the same
`hooks.allowFolder` → `api::Session::grantWriteRoot` path as ADR-2662, before the flow starts. Every caller is the
person acting: Open... (a native chooser), Recent and Continue (entries the person opened before), and a project
handed to Studio. Examples are already readable and are not granted. A refused grant is the Open-failed sheet. The
assistant's session still cannot receive grants (`mayReceiveGrants`), so this widens nothing an agent can reach.

## Consequences

- A project opens from anywhere the person puts it, as in any desktop application.
- Write access to the folder matches what `openProjectFolder` already gave the open project.
- Test: "A project the person opens from outside every read root is granted and opens" (`[adr2666]`).
