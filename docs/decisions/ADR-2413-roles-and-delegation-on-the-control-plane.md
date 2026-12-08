# ADR-2413: roles and delegation on the control plane (C2 Piece 2)

- Status: Accepted (2026-12-07), eng/c2-piece2
- Code: `src/ai/agent_roles.{hpp,cpp}` (the role table, the allowlists, `agents.json`), `src/ai/delegation.{hpp,cpp}` (the
  ledger), `src/ai/claude_stream.*` (task events), `src/ai/claude_session.*` (`--agents`, tickets, the reader feeds the
  ledger), `src/ai/claude_env.*` (the three caps), `src/api/attach_endpoint.*` (reusable tickets), `src/api/attach_call.hpp`
  and `src/api/jsonrpc_server.cpp` (`toolUseId`), `src/ai/tool_runner.*` (the actor's delegation, `byAgent`),
  `src/ai/control_plane.*` (drain, Stop, pause, `session.info.assistant.agents[]`)
- Tests: `tests/unit/test_c2_delegation.cpp`, `tests/integration/test_claude_delegation.cpp`, `tests/unit/test_api_attach.cpp`;
  the fake `claude` (`tests/tools/fake_claude.cpp`) plays subagents.
- Builds on: ADR-2405 (the actor), ADR-2321 (the attach endpoint). The Piece 0 contract check is the evidence for the
  Claude Code behaviour used here (Claude Code 2.1.330).

## Context

C2 runs the engine and art agents as Claude Code subagents inside the one `claude -p` child Studio already runs per project.
Piece 1 let the engine record an actor on every call; its `delegation` was empty. Piece 0 showed how Claude Code behaves with
`--agents`: inline `mcpServers` per agent load under Studio's flags, the main thread cannot see them, each delegation starts
a new relay process, `CLAUDE_CODE_DISABLE_BACKGROUND_TASKS=1` makes the `result` wait for the agents, a usage limit inside a
subagent is a silent retry then a failed agent, and the MCP `tools/call` carries `_meta["claudecode/toolUseId"]`.

## Decision

1. **Roles.** `orchestrator` (the `avgen` server; today's set), `engine` (`avgen-engine`; the same tool filter) and `art`
   (`avgen-art`; `asset.import`, `asset.get`, `render.capture` and the read-only tools, no other writes). The attach
   endpoint's own filter still applies on top (never `transaction.*`, the project lifecycle, the performance mode). The
   allowlist is `AttachOptions::offered`, built from the role table and the tool annotations.
2. **`--agents <run>/agents.json`**, mode 0600 in the endpoint's 0700 run folder, removed with it. `tools` is a JSON array.
   Each agent declares its own server inline, with its own ticket in that server's `env`. Models and effort per agent (engine:
   sonnet, medium; art: opus, high). The main thread's `--tools` and `--mcp-config` are unchanged; `--allowedTools` also
   names the agents' servers (they are invisible to the main thread). The file is kept for the life of the endpoint, not
   deleted at init, because Piece 0 did not show that Claude Code never rereads an agent's definition.
3. **Tickets are reusable.** A role's ticket may attach again from a descendant of the registered child, one live connection
   per role. A connection for a role still marked connected waits (within the handshake timeout) for the old socket's close to
   be seen, because the relay is terminated rather than saying goodbye (Piece 0, check 3), and is refused `role-connected`
   if it does not. The uid, descent and start-time checks are unchanged and are the real guard. `ticket-used` no longer exists.
4. **Caps, typed.** `CLAUDE_CODE_MAX_SUBAGENT_SPAWN_DEPTH=1`, `CLAUDE_CODE_MAX_CONCURRENT_SUBAGENTS=<n>` (default 2) and
   `CLAUDE_CODE_DISABLE_BACKGROUND_TASKS=1` come from `SessionVariables::subagents`. `extra` cannot carry a `CLAUDE_CODE_*`
   name (it is dropped), so no setting or harness can change them. The orchestrator's role text states the cap, because an
   over-cap `Agent` call is refused, not queued.
5. **The delegation instance** is the stream's join, not a guess. The reader thread feeds a `DelegationLedger` with every line
   before it is queued: an `Agent` `tool_use` on the main thread opens a delegation (id, role = `subagent_type`); a `tool_use`
   whose message has `parent_tool_use_id` maps that call's id to its delegation. The runner resolves
   `AttachCall::toolUseId` (the `_meta` key, read only on an attached connection) to a delegation only when the stream showed
   that chain AND the delegation's role equals the connection's role; otherwise the call is the role's alone. The runner waits
   up to 250 ms for a block the reader has not read yet. No FIFO matching.
6. **Ending.** The iteration ends only with no delegation outstanding: a `result` that arrives with one still running (belt
   and braces; the variable should prevent it) waits up to 10 s for its notification, then stops it and says so. Stop ends
   every delegation: SIGINT ends the child's whole turn (Piece 0, check 8), the ledger marks them stopped, the one
   transaction rolls back. A socket close ends a connection with no goodbye.
7. **A usage limit inside a subagent** (`tool_progress.subagent_retry` with a 429 or `rate_limit`, then `task_notification`
   `failed`) is the account's usage limit: the iteration pauses at its `result`, as it does for a limit on the main thread.
8. **Outcome and info.** `TaskOutcome::byAgent` (`{role: {toolCalls, changedTargets, jobs, tokens{in,out,cached}, seconds}}`;
   changed targets and jobs from `affected.attribution`, tokens from per-message `usage` keyed by `parent_tool_use_id` and
   deduplicated by message id, calls from the runner) and `delegations[]`. Activities `DelegationStarted` and
   `DelegationFinished`, and `Activity::delegation`. `session.info.assistant.agents[]` is `{role, state (idle, working, held),
   delegation, step, since}` for the orchestrator and each role.
9. **Delegation is on by default** (`ControlPlane::setAgents(enabled, maxConcurrent)`; off launches the child exactly as
   before). The settings page for it is Piece 6.

## Security

- A role is the connection's: the ticket names it, the client never does. `initialize`'s client name, `_meta` keys other than
  `claudecode/toolUseId`, and tool arguments cannot change it. `CallOptions::actor` is still honoured only on a Studio session
  and is set only by the runner (ADR-2405).
- A delegation is a label the stream vouches for. A made-up id, another role's call id, the Agent block's own id and the
  orchestrator's id all resolve to nothing. A hostile agent can lose its delegation label; it cannot gain another's.
- AV Gen never reads or holds a Claude token. The new code reads no environment, no `~/.claude` and no Keychain; a test
  scans it. The only secret it writes is the per-role attach ticket, which opens nothing for a process that is not a
  descendant of the child Studio spawned.
- The art role has no engine write tool; an agent cannot start another (depth 1).

## Not here

The Blender lane, the sandbox profile and produced-file diffs (Piece 3). The journal's `delegation` record and the thread's
rows (Piece 4). The agents settings, the 120-call and 20-minute caps and the weekly guard (Piece 6). The real-account demo
(Piece 8) must confirm the shape of a genuine usage-limit event inside a subagent, which Piece 0 could not force.
