# ADR-3068: a project file is parsed once per open

Status: accepted (2026-12-19), eng/project-loading-s1

Builds on ADR-440 (an open that replaces the project is offered the save prompt first).

## Context

An interactive open read and parsed the project's JSON five times: twice in `Application::opensADifferentProject` (once
through `world::isRecipeFile`), once more in `openAny`'s recipe check, once in `Engine::loadFile` to route it, and once in
`Engine::loadProject` to load it. Neon Dreams' document is 22 MB; each parse took about 130 ms of the main thread (Phase 1
`sample`).

## Decision

`core/json_file.hpp` keeps the last document read in one slot, keyed on the path and the file's exact bytes: every read
reads the file and compares it with the bytes the document was parsed from (a few milliseconds), so an edit between two
reads is always seen, and a hit is the document `nlohmann::json::parse(bytes, nullptr, false)` gives, the call each of the
four places made.

- The recipe check, the project check and `loadFile` read through it (`readJsonFile`).
- `loadProject` takes the document (`takeJsonFile`), which empties the slot.
- `loadFile`, `performOpen` and an abandoned open (no open pending and no save prompt showing) empty it (`forgetJsonFile`).

## Consequences

An open parses its document once. A document is held only while an open is under way.
