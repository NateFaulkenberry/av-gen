# ADR-2791: `project.localize_assets` imports the files kept outside the project, as one undoable edit

Status: accepted (2026-12-14), ui/114-self-contained-projects

## Decision

`Engine::localizeReferences` (tool `project.localize_assets {files?}`): for each outside file the project uses (the music,
its clips, the stems), copy it into `<project>/audio/` and rewrite every reference to it in memory
(`Engine::rewriteProjectFiles`, the walk `relocateProjectFiles` always did, now shared). Copy, not move. A name taken by a
file with the same bytes is reused; with other bytes the copy is `<stem>-<n><ext>`; two sources with the same bytes share
one copy. A failed copy removes what the call wrote. `files` limits it to named files (absolute, or relative to the
project folder), no `files` is all. Files the session may not read are named in `notImported`.

It is one undoable edit because the references live in the `assets.audio` and `assets.stems` blocks the edit capture
measures (ADR-2397): one `Cmd+Z` restores the old references (the copies stay in the folder, as after any import), and the
project is unsaved like after any edit. Nothing saves.

Overview's "Outside this project" lists the outside files, each with Import, and has Import all; with nothing outside the
section does not appear. The buttons call the tool through the operator session.
