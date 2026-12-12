# ADR-2484: `camera.frame_node` is cut

- Status: Accepted (2026-12-11), ui/114-d7-frame-node
- Builds on ADR-2480 (the camera tools), ADR-2481 (a shot has no subject).
- Code: `src/ai/engine_tools.cpp` (the tool), the generated catalogue, docs and `tool_ids.gen.hpp`, the scene-authoring skill.
- Tests: `tests/unit/test_ai_tools.cpp`, `tests/unit/test_api_live_policy.cpp`.

## Context

Owner decision D7 (2026-12-11). `camera.frame_node` pointed the camera at a node from a guessed radius (the scene's extent scaled by the
node's scale), which is an aim-at-a-subject move; the camera looks where it travels. Nothing in Studio called it.

## Decision

The tool is deleted outright, with no alias. `camera.set` places the camera and `camera.get` reads it; an assistant that wants a node in
shot reads its bounds and sets a pose. The one test that used it to set up a framing check now sets the pose itself.

Removing a tool is a breaking catalogue change (ADR-2150, test T5), so `api::kApiLevel` goes 3 -> 4 and the baseline is rewritten in the
same commit. No tool changed its contract, so no `since` moves.
