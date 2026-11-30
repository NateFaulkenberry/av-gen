# ADR-2297: the Opening pill clears at the top of every frame with no open pending

- Status: Accepted
- Date: 2026-11-29
- Programme: Studio UI overhaul (114), Phase B follow-up

## Context

The canvas shows an "Opening <name> -- <stage> (i/n)" pill while a project loads. Two things turned it on:

- the deferred open (`Application::beginOpen`), which names the file and paints that name for one frame before
  the load runs;
- the engine's load reporter (`Engine::setLoadReporter`), which fires for every project load, whoever started it.

Only the deferred open turned it off, from `servicePendingOpen` after its own load. Every other load left the pill
on its last stage, "Finishing (9/9)", with an empty name: two spaces before the `--`. That covers a start-up
`--project`, and since Phase B the operator session's `project.open`, which Home, New, Open, Recent and Overview
all use. The owner reported it on main 243c24b4b. The Phase A baseline captures already show it for a start-up
`--project`.

## Decision

The pill's state moves out of `ControlPanel` into `ui::LoadIndicator` (`src/ui/load_indicator.hpp`). It is
ImGui-free and has three verbs:

- `requested(name)`: the deferred open;
- `reported(stage, index, count)`: the engine's reporter;
- `frameStarted(openPending)`: clears the pill.

`Application` calls `frameStarted(pendingOpen_.has_value())` once per frame, straight after servicing the deferred
open. Loads run synchronously on the main thread, so no load can be in progress at the top of a frame unless one is
about to be serviced. That single clear covers success, failure, and every caller. The clear beside the deferred
caller is removed; no second clear is added beside any other caller.

The pill's text comes from `LoadIndicator::text()`, which omits a missing name instead of leaving a gap.

## Consequences

- A load started from a session call pumped mid-frame can show its final stage for that one frame. It is gone on
  the next.
- Studio's own app-state "Opening" body (`ProjectController::openingName_`) is a separate fact. The controller
  already clears it when its flow finishes.
- Tests: `tests/unit/test_load_indicator.cpp` drives a direct engine load, the operator session's `project.open`
  and a failed open through the indicator exactly as `Application` wires it.
