# ADR-2690: the Studio E2E suite drives Studio in-process, through ImGui's own test hooks

Status: accepted

## Context

The owner, 2026-12-13: "since I'm still discovering a lot of bugs manually let's try building a test suite for studio"
(spec: ~/Desktop/av-gen-review/114-studio-ui-overhaul/64-studio-e2e/SPEC-from-owner.md). Five defects found by hand that
day had passed every gate. The notes one shows why: the existing drivers (the acceptance demo, ADR-2520, and most
`--ui-script` arms) act through the workspaces' own functions -- the same calls a button makes -- so a button whose
click never reaches it (an InvisibleButton taking the active id, a window drawn over it) passes.

Studio is native C++ on SDL3 and Dear ImGui (docking), one OS window, no multi-viewports. Browser tools do not apply.
Dear ImGui Test Engine is the usual tool; it is a separate download with its own licence (free for small or
non-commercial use, paid otherwise), and the owner approved a download if needed.

## Decision

No download. Dear ImGui itself carries the test-engine hook points: built with `IMGUI_ENABLE_TEST_ENGINE`, every item
calls `ImGuiTestEngineHook_ItemAdd` (id, rectangle) and most widgets `ImGuiTestEngineHook_ItemInfo` (label; checkable,
checked, openable, open, inputable), gated at run time by `GImGui->TestEngineHookItems`. We implement the hooks
(`src/imgui_hooks/e2e_hooks.cpp`, compiled into the imgui target and forwarding to `ui::e2e::ItemRegistry`), and
nothing is linked that the repository does not already have.

- The registry keeps the last frame's items. A test finds a control by its window and its words
  (`in(kNewProject, "Create")`), never by coordinates.
- Tests are ordinary C++ step lists (`app/e2e/tests_*.cpp`) run inside Studio's frame loop by `e2e::Driver`, a friend
  of `Application` like the demo driver. A step acts, then checks real state: the store, the session's tools,
  history, files on disk. A screenshot is evidence, not a verdict.
- `avgen --e2e <filter> --e2e-out <dir>` runs it. `tools/studio-e2e/run.sh` is the one command.

The hooks are off unless `--e2e` turns them on. A person's Studio pays one bool test per item.

## Consequences

Any control ImGui submits with an id can be found, including ones no one gave a stable id: the label is the selector.
Two controls with the same words in one window need `index` or their `##id`. Custom-drawn regions that submit no item
(canvas pictures) are reached through the item that hosts them (the InvisibleButton over a viewer) or a rectangle the
host exposes.
