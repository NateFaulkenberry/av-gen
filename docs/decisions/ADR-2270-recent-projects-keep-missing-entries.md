# ADR-2270: Recent projects keep missing entries, with times and the last workspace

- Status: Accepted (2026-11-27), ui/114-project (Studio UI overhaul, Phase B, specialist A1; plan `114-studio-ui-overhaul/03-phase-a/PHASE-A-PLAN.md`)
- Code: `app/recent_files.*`; `Application::rememberProject` and Export Bundle in `app/application.cpp`

## Context

`RecentFiles::pruneMissing` ran at every launch and silently deleted entries whose file was absent, so a project on
an unplugged drive or in a renamed folder vanished from the list. Home (plan section 3) needs when each project was
last opened, and plan Q-N8 puts the last workspace per project in Studio preferences, keyed by path. Export Bundle
added the bundle to Recent through `rememberProject`, which also re-read the render settings and reopened the
outputs as if the bundle had become the open project.

## Decision

1. An entry whose file is missing is kept. `presence` answers Present or Missing with one stat when the list is
   drawn, never cached. `relocate` (Locate) moves an entry in place, keeping its time and its workspace memory, and
   merges with an entry already at the new path. `remove` drops it and its memory. `pruneMissing` is cut.
2. `opened(path, when)` records the time (seconds since the epoch); it replaces `add`.
3. The workspace each project was last left in is remembered by path, newest first, capped at 100 independently of
   the 10-entry list.
4. The store is version 2 (`entries: [{path, lastOpened}]`, `workspaces: [{path, workspace}]`). A version 1 list
   (paths only) loads with no times and is written back as version 2: a data upgrade of the person's list, not an
   alias.
5. Export Bundle no longer calls `rememberProject`. The legacy File > Open Recent menu, which has no Locate, shows the
   present entries.

## Consequences

- Home shows every recent project, the missing ones marked with Locate and Remove.

## Revisit triggers

- Recent compatibility ("needs a newer AV Gen", E14) once the engine reports `engine.requires`.
