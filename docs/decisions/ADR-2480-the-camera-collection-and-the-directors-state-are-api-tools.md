# ADR-2480: the scene's camera collection and the director's state are API tools

- Status: Accepted (2026-12-11), ui/114-g9
- Builds on ADR-245 (the camera collection), ADR-582 (a parked cut), ADR-2150 (the tool catalogue).
- Code: `src/ai/engine_tools.cpp` (`camera.get`, `camera.add`, `camera.remove`, `camera.set_rig`); `src/app/camera_director.{hpp,cpp}`
  (`cutSettingsStale`, `noteCutSettings`, `clearCutSettings`).
- Tests: `tests/unit/test_ai_tools.cpp` (`[camera]`), `tests/unit/test_api_live_policy.cpp`.

## Context

G-9 retires the Cameras and Auto-director panels. Everything the panels did that Edit keeps (add, delete and edit a
camera, read which one is live, read what the last cut made of each section) had to be reachable without a panel, and
Claude could do none of it but by `document.patch` on `/cameraDirection`, which rebuilds the whole scene.

## Decision

- `camera.add {name?, position?, target?, lensMm?, autoDirector?}`, `camera.remove {name}` and `camera.set_rig {name,
  position?, target?, lensMm?, autoDirector?}`. Each goes through `Engine::setCameraDirection` or the camera's own base
  values, with no scene rebuild; each is undoable (the edit capture records the collection) and Paused during a live show,
  as `camera.set` is. None takes a node to aim at: the camera looks where it travels.
- `camera.get` gains `cameras[]` (id, name, main, live, reason, lensMm, autoDirector, follows, eventScenario, animated,
  position, target) and `director` (mode, steering, parked, hasCut, stale, summary, sections[]).
- **Stale.** `installSequence` (every director mode) records the settings the cut was made with; `stale` is true when the
  project's director settings now differ, in the same scene. The record is session state: a cut loaded from a file has none,
  and Discard clears it. A setting changed while the director steers only edits the saved setting (the owner's decision D1,
  option B); the film changes when someone asks for a re-cut.

## Alternatives considered

Re-cutting automatically on every setting change, for every source (+1.5 ed; a re-cut's cost is unmeasured and a Claude patch
would silently rewrite the film), and only from Edit (two rules). Both rejected for one rule: a cut changes when asked.

## Consequences

`camera.set_rig` refuses the main camera (use `camera.set`). Camera names must be unique for the tools to find them. `tools/gen_api.sh`
output and `tool_ids.gen.hpp` carry the three new ids.

## Revisit triggers

`camera.direct` tools (Enable, Disable, Resume, Discard) are D6, later and outside G-9.
