# ADR-3362: Nothing of Create's runs by the clock during a show, and listing outputs does not hold a frame

- Status: Accepted (fix/show-pacing).
- Amends ADR-2163 (`output.list`) and ADR-2360 (Create's Results).
- Code: `src/ui/workspace/create_results_logic.{hpp,cpp}` (`ResultsPoll`), `src/ui/workspace/create_workspace.cpp`,
  `src/ui/workspace/render_workspace.cpp`, `src/ai/tool_context.hpp` (`finishElsewhere`), `src/api/session.{hpp,cpp}`,
  `src/api/render_tools.cpp`.
- Tests: `tests/unit/test_api_jobs.cpp`, `tests/unit/test_create_results_logic.cpp` (`[adr3362]`).

## Problem

A real show, watched from outside with ScreenCaptureKit, held one picture for 84-117 ms every 15.0 s. Create asked for
the project's outputs every 15 s in every workspace, Perform included. The call was "deferred", which chose the moment
and not the thread: its body ran on the host thread (Studio's frames), walked the project's folders, parsed every
manifest and serialised the whole scene to compare one hash. (The 15 s grid is measured; that this call is the whole of
those stalls is to be confirmed in a real window.)

## Decision

1. `ResultsPoll` decides when Create asks. Something that happened (a project opened, an iteration began or ended, a job
   finished) asks in any workspace; the 15 s look for files made elsewhere, only while Create is on screen; during a show,
   nothing, and what came due is asked once when it ends. The Render workspace asks nothing during a show either.
2. A read may hand the part of its work that needs no engine to the caller's thread
   (`ToolContext::finishElsewhere`; `Session::call` runs it). `output.list` does: the host thread only resolves the
   folder. A caller that is the host thread (a one-shot client) runs it there, as before.
3. The scene's hash is asked for only when a manifest names a scene, and hashed on the caller's thread. During a show the
   scene is not serialised at all: the hash worked out before the show answers while nothing was edited since, and
   otherwise `current` is `null`, "not known".

## Consequences

- `current` can be `null`, which clients must not read as "older". Studio shows neither label for it.
- Outside a show the document is still made on the host thread, once per call that needs it.
