# ADR-2420: the journal and the Create thread know the agents (C2 Piece 4)

- Status: Accepted (2026-12-08), ui/114-c2-piece4
- Code: `src/app/workspace_journal.{hpp,cpp}` (the `delegation` record, the agent `message` role, `byAgent` on the outcome),
  `src/ui/workspace/create_logic.{hpp,cpp}` (`DelegationView`, `delegationViews`, the sync that writes them, the Steps
  filter), `src/ui/workspace/create_thread_logic.{hpp,cpp}` (the delegation row, the header line, the Working line),
  `src/ui/workspace/create_results_logic.{hpp,cpp}` (authors from `provenance.actor`, agent previews),
  `src/ui/workspace/create_workspace.{hpp,cpp}` (the row's drawing, the filter chips, `--capture-ui-open create-expand`
  and `create-steps:<agent>`)
- Tests: `tests/unit/test_create_agents.cpp`; the capture script `tests/data/studio/create-c2-*.ai-script.json` runs the
  fake `claude` (ADR-2413) through the real runner.
- Builds on: ADR-2413 (the ledger, `TaskOutcome::byAgent` and `delegations`, the delegation activities), ADR-2405
  (`provenance.actor`), ADR-2360 (the Create frame), the C2 plan (`26-plan-c2-multi-agent`, sections 3.2, 5.1, 5.2, 5.3 and 7).

## Context

Piece 2 made the control plane say who did what: an iteration's outcome carries `byAgent` and its delegations, the task's
activities say which agent made each call, and each finished render job names its actor. Nothing wrote that to the journal and
the thread still showed every call as the orchestrator's. Piece 3 (the art lane) is built in parallel, so this piece uses the
plan's shapes and the fake `claude`.

## Decision

1. **The `delegation` record** (journal version 1, additive: an older reader counts it as an unknown type).
   `{id: "<iteration>/<tool_use id>", iteration, agent, description, state (running|completed|failed|stopped), startedAt,
   endedAt, toolCalls, tokens, produced: [{path, bytes, sha256}], at}`. Every value is copied from the control plane's
   `TaskOutcome::delegations`; the journal computes nothing. It is written when the iteration ends, before the outcome, one
   record per delegation, and superseded by id like a message. `produced` is read from the delegation's JSON when Piece 3 adds
   it (project-relative paths) and is empty until then.
2. **`outcome.byAgent`** is copied verbatim into the outcome record and read back; null when the iteration ran without agents.
3. **The agent `message` role.** An agent's closing words (the ledger's `summary`, from Claude Code's task notification) are a
   message with `role: "agent"`, `agent` and `delegation`, id `<iteration>/a/<tool_use id>`. A message of that role with no
   `agent` is invalid. `--forward-subagent-text` is not turned on: the closing words are the one thing the thread needs, and
   the stream already carries them.
4. **One row per delegation** in the thread, folded, live while it runs, and from the journal after a restart. It carries the
   chip (ART, ENGINE: a word, never colour alone), what was asked, the state (Working, Held: decision, Held: show, Done,
   Failed, Stopped, Rolled back), the calls, files and tokens, and, when opened, the agent's calls, the files it made and its
   own words. The agent's calls are not rows of the thread; the orchestrator's own calls are unchanged. Stop is the
   composer's, for everything, as the plan says. Steps are kept only for the run that made them, as in Details.
5. **The header** names each running agent and its step ("Art: blender run 41 s, Engine: route.add 12 s"); with none running it
   reads as before. The Working line counts the agents.
6. **Details > Steps** gets a chip per agent (All, Orchestrator, Art, Engine), only when an agent worked; each step line is
   tagged with its agent's chip. A delegation's Details button opens the iteration filtered to that agent.
7. **Results are authored by `provenance.actor`**: avgen or assistant is "Orchestrator", engine "Engine agent", art "Art agent".
   The person and an outside client (`mcp:...`) defer to the job feed's source, as before.
8. **Art previews** are PNGs under a `preview/` folder in a delegation's `produced[]`. They are result cards authored "Art
   agent", in the iteration that asked for them, and the result viewer takes them like any still. The card's id is
   `agent:<delegation>:<path>`, so no render job is invented. The path is checked on disk by the view only.
9. **Colours.** The four speakers use existing kit tokens: You `accent`, Orchestrator `agent`, Art `draft`, Engine
   `processing`. No token is added. If the owner wants two new tokens, that is a kit change with its contrast test.

## Not here

The agent item in the status bar, the change list's agent filter, the decision card naming its agent and Details > Usage
(Piece 5), the Settings page and the call and time caps (Piece 6). The weekly share and the "waiting for art" state the plan's
sketch draws: the ledger has no waiting state, so a delegation is Working until it ends.
