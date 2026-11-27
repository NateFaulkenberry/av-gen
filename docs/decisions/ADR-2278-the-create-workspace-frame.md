# ADR-2278: The Create workspace frame on today's single-agent control plane

- Status: Accepted (2026-11-27), ui/114-create (Studio UI overhaul, Phase B, A2; plan section 5.2)
- Code: `ui/workspace/create_workspace.{hpp,cpp}` (drawing), `ui/workspace/create_logic.{hpp,cpp}` (ImGui-free:
  `IterationLog`, `CreateModel`, the status mapping, the gates), `ui/shell/shell.{hpp,cpp}` (`ShellHost::drawWorkspace`)
- Tests: `tests/unit/test_create_logic.cpp` (`[ui][create]`)

## Decision

- The Create workspace draws four regions into its own kept-alive dock tree (`ws/create`): the **iteration rail**
  (newest first: number, state glyph, request, state), the **result region** (a labelled placeholder for Phase C1's
  result viewer), the **task card** (request, state, summary, error, what changed, Undo iteration, Stop, a decision
  for a proposed plan) and the **composer** across the foot (Send, Stop).
- An iteration is one control-plane task. The card and the rail read only the task, its activities and its outcome
  (live), or the journal's copy of the outcome (an earlier run). Nothing in the workspace calls the engine.
- **Steps**, the transcript of tool calls and model text, is behind a disclosure, closed by default, so the workspace
  does not drift back into a chat log.
- **Not configured:** with no provider, the card shows "Connect an AI provider" with Open Settings (Settings is in
  Advanced until the shell has its own), and the composer says the same in one line. Earlier iterations stay readable.
- **What changed** lists the parameter paths the transaction reports today. Grouped rows (Scene, Look, Reactivity,
  Files, Renders) wait for the transaction's `affected` block.
- The shell gains one hook, `ShellHost::drawWorkspace(id, dockspace, rebuild)`: a workspace that returns true draws
  its own body, and the shell draws the labelled empty state otherwise.
- The store's `agents` slice is the projection of this run's iterations, so the status bar's agent item follows them.

## Consequences

- During a show, Send is refused with the show's reason and the draft is kept, never queued; Stop is live-safe.
- Below the 1280 pt breakpoint the regions do not collapse yet (the region plan's narrow layout is a later step).

## Revisit triggers

- Phase C1: the result viewer replaces the placeholder; decision cards replace the plan buttons; the one-writer guard.
- Phase C2 (E7): the agent strip and per-agent rows.
