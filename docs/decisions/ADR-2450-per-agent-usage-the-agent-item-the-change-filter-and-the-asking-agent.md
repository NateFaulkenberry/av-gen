# ADR-2450: per-agent usage, the agent item, the change filter and the asking agent (C2 Piece 5)

- Status: Accepted (2026-12-09), ui/114-c2-piece5
- Code: `src/ui/workspace/create_usage_logic.{hpp,cpp}` (usage rows, the weekly share, Details > Usage's lines),
  `src/ui/workspace/change_set_logic.{hpp,cpp}` (actors on rows, the agent chips and filter),
  `src/ui/workspace/create_decision_logic.{hpp,cpp}` (the card names the asking agent), `src/ui/workspace/create_logic.{hpp,cpp}`
  (`agentLines`, the weekly probe, `LiveAgents`), `src/ui/shell/status_logic.cpp` (the agent item and its tooltip),
  `src/ai/{agent_task,tool_runner,control_plane}.{hpp,cpp}` (`Decision::agent`, `ControlPlane::liveByAgent`),
  `src/app/workspace_journal.{hpp,cpp}` (`decision.agent`, `outcome.weekly`), `src/ui/workspace/create_workspace.{hpp,cpp}`
  (the chips, the Usage section)
- Tests: `tests/unit/test_create_usage.cpp`
- Builds on: ADR-2413 (`byAgent`, the ledger), ADR-2420 (the journal and thread know the agents), the C2 plan
  (`26-plan-c2-multi-agent`, sections 5.2 to 5.5, 6.4 and 7)

## Decision

1. **Status bar.** With agents running, the item reads "Claude · 2 agents: Art blender.run 41 s · Engine route.add 12 s" (the
   step cut at 18 characters). Held, paused and deciding read as they do today, and an iteration with no delegation is
   unchanged. The tooltip has one line per agent: what it is doing (the orchestrator "waiting for agents" while any works),
   calls, tokens (in + out) and model, then "This iteration so far: about 1.4% of the weekly limit". A click still opens Create.
2. **Usage numbers** are `byAgent`, copied: live from `ControlPlane::liveByAgent` (the ledger's per-message sums by role, the
   runner's call counts), final from the outcome. The model is the role table's; the orchestrator's is Settings'. No cost in
   money is shown (plan 6.4).
3. **Weekly share.** `Iteration::weeklyBefore/After` are Claude Code's weekly utilisation (a `seven_day*` report only), read when
   the log first sees the task and when it ends, and written to the outcome as `weekly: {before, after}` (additive). The share is
   never negative (a window that reset in between) and is not shown when either reading is missing.
4. **Change list.** Rows carry the roles `affected.attribution` names (a Look row, the union over its values; a route is matched by
   source, target and component). Chips (All, Art, Engine, Orchestrator, others, Unattributed) count the rows each agent named and
   filter them; they appear only when an agent other than the orchestrator named a change, and "Unattributed" only when a row has
   it. Each row ends in a word (ART, ENGINE, ORCH, UNATTRIBUTED), never colour alone. The chips wrap to the drawer's width.
5. **Decision cards.** `Decision::agent` is the role whose connection made the call (never the model's word). The card reads
   "Art agent asks"; the header chip stays "Waiting for you"; the closed row reads "Art agent asked: ...". The journal keeps it
   (`decision.agent`); an older record has none and reads as before. One decision at a time, the default never destructive, and every
   write refused while it is open are unchanged.
6. **Details > Usage** lists the iteration's agents (agent, model, in and out tokens, cache) with the iteration's length, the account and
   the weekly line "60.4% -> 61.9% across this iteration (from Claude Code's reports)". A restarted project reads it from the journal.

## Not here

The 90% weekly warning before sending belongs to Piece 6 (the weekly guard, "Settings and limits"); it reads the same stored
usage this piece reads (`claude::usage`). The ledger has no "waiting for art" state for a delegated agent, so a running
delegation shows its step and a finished one shows "done".
