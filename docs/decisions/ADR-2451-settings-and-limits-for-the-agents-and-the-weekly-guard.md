# ADR-2451: Settings and limits for the agents, and the weekly guard (C2 Piece 6)

- Status: Accepted (2026-12-09), ui/114-c2-piece6
- Code: `src/app/claude_accounts.{hpp,cpp}` (`AgentChoice`, `AgentSettings`, the reader's checks), `src/ai/agent_roles.{hpp,cpp}`
  (`AgentPlan`, `agentRoles(blender, plan)`), `src/ai/agent_task.hpp` (`TaskLimits::forAgents`),
  `src/ai/control_plane.{hpp,cpp}` (`setAgents`, `agentRolesNow`, `limits`), `src/app/application.cpp` (`applyClaudeSettings`),
  `src/ui/settings_panel.{hpp,cpp}` (the Agents section), `src/ui/workspace/create_logic.{hpp,cpp}` (`weeklyGuardText`,
  `agentModelsOf`), `src/ui/workspace/create_workspace.{hpp,cpp}` (the prompt), `src/ui/workspace/create_usage_logic.{hpp,cpp}`
  (models as Settings has them)
- Tests: `tests/unit/test_settings_limits.cpp`
- Builds on: ADR-2413 (roles and delegation), ADR-2419 (the art lane and its Blender paths), ADR-2420 (the thread knows the
  agents), ADR-2450 (the stored weekly usage), the C2 plan (`26-plan-c2-multi-agent`, sections 6.5 and 7, owner decisions of
  2026-12-07)

## Decision

1. **Settings > Claude > Agents** is a table of three rows, Orchestrator, Engine agent and Art agent, with On, Model and Effort.
   The orchestrator is always on and its row sets the model and effort the assistant already had (`claude.model`, `claude.effort`).
   Defaults: engine agent on, Sonnet, medium; art agent on, Opus, high. Models are the aliases Claude Code resolves (Opus,
   Sonnet, Haiku); efforts are low, medium, high, extra high and max. A full model name typed into the settings file is kept and
   shown as it is. **Agents at once** is 1 to 3, default 2, and becomes `CLAUDE_CODE_MAX_CONCURRENT_SUBAGENTS`. Below it, two
   path fields for Blender and blender-mcp (empty: found where they usually are) and, when the art agent has no Blender tools,
   the reason. A change applies to the next message. Nothing in the section is a credential.
2. **The settings reader** keeps each field's default when it is missing or unusable (a model name that is not
   `[A-Za-z0-9._:[]-]` up to 64 characters, an unknown effort, a non-boolean switch) and logs it; it clamps agents at once; it
   drops a relative Blender path; a token-shaped value is refused for the whole section, as before. A settings file from before
   this piece (only the Blender paths) reads with the defaults for the rest. No migration, no alias.
3. **Roles from a plan.** `agentRoles(blender, plan)` leaves a switched-off role out, so it has no ticket, no MCP server and no
   mention in the orchestrator's text, and overrides a role's model and effort. The prompts stay Studio's. With both agents
   off the launch is the one from before delegation. The status bar and Details > Usage show the models Settings gives.
4. **Caps.** `TaskLimits::forAgents`: with an agent on, an iteration may make 120 tool calls instead of 64; while the art agent is
   on and its lane can run (Blender and blender-mcp found, the sandbox there) it may last 20 minutes instead of 300 seconds.
   Only the defaults rise: a cap set to anything else, lower or higher (a person's, or a test's small budget), is kept as given. Time held for a decision or a show is not counted, as before. `ControlPlane::limits()`
   returns the effective caps, so the runner, the time check and the budget notes all use them. "While art is in use" is read
   as "while the art agent can run": the cap cannot wait for the first Blender call, because the first call may itself be late.
5. **The weekly guard.** Before a message starts an iteration (Send, and Request revision), if the active account's stored weekly
   utilisation, the same reading Details > Usage uses (`claude::usage`, a `seven_day*` report), is at or above 90%, Create
   shows "This account is at 91% of its weekly limit." with **Send anyway** and **Switch account**, above the composer, and the
   message stays in the box. Send anyway sends that one message (the next is asked about again). Switch account switches to
   the other signed-in account when there is exactly one, otherwise it opens Settings > Claude; either way the next send is
   checked against the account then active. No reading (Claude Code reported no weekly figure) means no prompt. A message that
   only joins a running iteration's queue is not asked about.

## Not here

The agent item's tooltip and Details > Usage are Piece 5's. Nothing here reads a Claude credential or `~/.claude`.
