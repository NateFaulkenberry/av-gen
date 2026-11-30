# ADR-2322: The control plane runs Claude Code; the providers, the credential store and the model loop are removed

- Status: Accepted (2026-11-29), eng/claude-control-plane (U-20; plan `114-studio-ui-overhaul/05-claude-accounts/PLAN.md`
  §2.2-2.6, §5, §8)
- Code: `ai/claude_env.*` (`claude_env::accountEnvironment`, `scrubbedVariables`, `isScrubbed`), `ai/claude_stream.*` (`parseStreamLine`,
  `classifyInterruption`, `userMessageLine`, `parseCliVersion`), `ai/claude_session.*` (`ClaudeSession`,
  `claudeArguments`, `claudeMcpConfig`, `claudeProjectKey`), `ai/tool_runner.*` (`ToolRunner`), `ai/control_plane.*`
  (`ControlPlane`, `ClaudeSetup`), `app/claude_accounts.*` (ADR-2298's `ClaudeSettings`, extended), `ai/agent_task.*` (was
  `ai/orchestrator.*`: `AgentTask`, `TaskState`, `Activity`, `TaskOutcome`, `Usage`, `TaskPause`), `ai/context.*`
  (`claudeRoleText`), `app/workspace_journal.*` (`JournalSession`, `sessionRecord`), `ui/workspace/create_logic.*`
- Tests: `tests/unit/test_claude_env.cpp`, `tests/integration/test_claude_control_plane.cpp`, the ported
  `test_ai_control_plane`, `test_directing_agent`, `test_directing_evaluate_agent`, `test_director_undo`,
  `test_create_logic`; the fake `claude` `tests/tools/fake_claude.cpp` with `tests/integration/fake_claude_rig.hpp`;
  the hidden contract test `tests/integration/test_claude_cli_contract.cpp` `[.claude-cli]` with
  `tests/tools/claude_contract_stub.py`

## Context

The owner chose option A of the Claude accounts plan: Studio's assistant is the unmodified Claude Code the person
installed, signed in with their own Claude account through Claude Code's own flow, and AV Gen never reads, stores or
passes a token (no Console API key fallback, no `setup-token`). U-17 (ADR-2321) gave Claude Code a way into Studio's
running engine. Until now the assistant was an in-process loop over AV Gen's own provider adapters (OpenAI, Gemini,
OpenAI-compatible, Anthropic over HTTP) with keys in the Keychain.

## Alternatives considered

1. The Agent SDK in a Node or Python sidecar. It drives the same binary through the same protocol, adds a runtime,
   and the terms single it out for API-key authentication.
2. Keep the provider adapters beside Claude Code, as a fallback. Two loops, two tool paths, a credential store kept
   only for the fallback; the owner asked for no API key.
3. `claude -p` as a child, stream-json both ways, its tool calls through the attach endpoint into a runner that is
   the old `Orchestrator::invoke` moved out of the loop, behind the `ControlPlane` task API the Create workspace
   already reads.

## Decision

Option 3, with no shims.

1. **The child.** `ClaudeSession` spawns `claude -p --input-format stream-json --output-format stream-json --verbose
   --model M --effort E --mcp-config <run>/mcp.json --strict-mcp-config --setting-sources user
   --tools "Read,Task,ToolSearch" --allowedTools "mcp__avgen__*,Read(<project>/**)" --permission-mode dontAsk --permission-prompts none
   --append-system-prompt <role text> --add-dir <project> --max-turns N` and `--session-id <uuid>` or
   `--resume <absolute transcript path>`, with the project folder as its working directory, in its own process group,
   only descriptors 0-2 inherited. One attach endpoint per launch; `mcp.json` (0600, in the endpoint's 0700 run folder)
   has one server, `avgen`, running `<Studio's executable> mcp --attach <socket>` with the ticket in its `env` block,
   and is deleted as soon as the relay has attached. `ToolSearch` is in the allowlist beside the plan's `Read,Task`:
   with AV Gen's ninety-odd tools, Claude Code 2.1.330 defers MCP tools behind its tool search, and without the tool
   they cannot be loaded at all. A new child's tool calls are held until its init line has been read and its version
   accepted.
2. **The environment** comes from one place, `claude_env::accountEnvironment` (the accounts branch's API, with a session overload), which the account flows (Studio's
   `claude_accounts`) use too: the parent's environment minus `ANTHROPIC_API_KEY`, `ANTHROPIC_AUTH_TOKEN`,
   `CLAUDE_CODE_OAUTH_TOKEN`, `CLAUDECODE`, every `CLAUDE_CODE_*`, `CLAUDE_CONFIG_DIR` and `AVGEN_ATTACH_TICKET`; plus
   `CLAUDE_CONFIG_DIR` (the account's folder, always) and `CLAUDE_CODE_PROJECT_DIR_NAME` (the project key, a hash of
   the folder's real path). A caller's extra variable with a scrubbed name is dropped.
3. **The stream.** `parseStreamLine` reads system/init (session id, version, tools, MCP servers), assistant (text,
   tool_use, `error`), the tool-result echo, result (`is_error`, `api_error_status`, `num_turns`, `usage`,
   `permission_denials`), rate_limit_event, system/api_retry and permission events; anything else is ignored and a
   line that is not JSON is skipped. `classifyInterruption` names a usage limit or a needed sign-in (ADR-2323).
   Claude Code older than 2.1.318 is refused at its init line.
4. **Lifetime.** The child starts on the first message of a project and stays; each iteration is one user message
   and ends at its `result`. The plane closes the child's input after ten idle minutes, when the project's folder
   changes, or when the account changes; the next message resumes the conversation from its transcript's absolute path
   (a different account resumes the previous account's file in place). One child per project: a lock file beside the
   transcript names the child and its Studio; a lock whose Studio is alive and is not this one refuses, and a child a
   gone Studio left behind is ended at the next launch. Quit ends the child.
5. **The ToolRunner** is `Orchestrator::invoke` behind the attach hook, run on its own worker, one call at a time:
   `transaction.*` refused, the iteration's transaction opened lazily on the first mutating tool with
   `Irreversible::Accept`, the task's cancel token, proposals (AwaitingApproval), deferred recordings, watches and
   evaluations waited for off the host thread and settled on it, the observation chain, one ToolStarted and one
   ToolCompleted or ToolFailed per call with the change log, the tool-call and wall-time caps. Each activity carries
   the connection's role (`Activity::agent`). The transaction closes when the plane says the iteration ended: commit
   on a successful `result`, roll back on Stop or failure. Q5: a lifecycle tool's `ifDirty` is no longer forced to
   `discard` (and the endpoint does not offer the lifecycle tools). Approve and reject move here unchanged.
6. **The ControlPlane** keeps its task API (`submit`, `currentTask`, `history`, cancel, approve, reject, modify,
   regenerate, `AgentTask`, `Activity`), so Create's iteration and journal code is unchanged. `submit` sends one user
   message: the request, its briefing and `ambientContext` (the changing scene context goes in every message; the
   fixed role text is `--append-system-prompt`, which Claude Code records once). Modify and Regenerate are new
   messages in the same session. The turn cap is `--max-turns`; reaching it, or a tool or time cap (which SIGINTs the
   turn), commits what was done and says so. Stop cancels the running call, rolls back, then SIGINTs the child.
   `setProject(folder, resumeSession)` and `conversation()` carry the project and its Claude session.
7. **The journal** gains a `session` record `{claudeSession, account}`, written when the conversation or its account
   changes; a reopened project's Create passes it back to `setProject`, so the conversation continues.
8. **Settings.** ADR-2298's one `claude::ClaudeSettings` (Claude Code's path, the accounts as ids and labels, the
   active one; its reader refuses anything credential-shaped) gains the assistant's `model`, `effort` and `limits`.
   The old `ai` section is dropped on read with a log line. `Application::applyClaudeSettings` points the plane at the
   active account's folder (`claude::accountDir`), the shared transcripts (`claude::transcriptsDir`) and the binary
   `claude::locateClaude` finds, and runs again on every settings save, so an account switch in the account menu or
   Settings > Claude applies to the next message.
9. **Removed, no shims:** `ai/provider.*`, `ai/providers.cpp`, `ai/http.*`, `ai/http_darwin.mm`, `ai/http_portable.cpp`,
   `ai/credentials.*`, `ai/scripted_provider.*`, the loop in `orchestrator.cpp` (`Orchestrator`), `ProviderConfig`,
   `ProviderStatus`, `AiSettings`, `setProviderTransportForTesting`, the `AVGEN_AI_<ID>_KEY` overrides, the Settings
   provider rows, endpoints, model fields and key field, the Keychain backend and the Security framework link, and
   `tests/unit/test_ai_provider.cpp`. Settings > Claude is ADR-2298's account section.
10. **Tests.** The fake `claude` (built only with the tests) takes Studio's real argv and refuses anything else,
    checks the environment, starts the relay from `mcp.json` exactly as Claude Code starts a stdio MCP server, plays a
    script in the old ScriptedProvider turn format (plus scripted rate_limit_event, api_retry, a 429 result and a
    sign-in failure), keeps a transcript `--resume` continues, and ends a turn on SIGINT. `--ai-script` runs it (found
    from `AVGEN_FAKE_CLAUDE` or the build's `tests/` folder), so the headless scripted runs and the `--ui-script`
    Director arms drive the real bridge. The `[.claude-cli]` contract test runs the real binary against a local stub
    with a throwaway account folder.

11. **Found by the contract test, fixed here:** a tool declared with no arguments had `inputSchema.properties: null`
    (`schema::object` passed a null through), and Claude Code refuses a whole `tools/list` with one such tool, so none
    of AV Gen's tools reached the model. `schema::object` now always writes an object; the catalogue is regenerated;
    a test checks every tool's input schema.

## Consequences

- The assistant is Claude Code's loop: AV Gen's tools, through MCP, are its whole way to change the project; it may
  Read the project folder and use subagents, and has no shell and no file editing.
- AV Gen holds no credential and has no code that could hold one.
- A project's conversation lives in Claude Code's transcript; Studio keeps only its id (and the account) in the
  journal. A transcript a moved project cannot find starts a new conversation (priming it from the journal is open,
  OQ6).
- `--ai-prompt` runs the real child on the signed-in account; `--ai-script` needs the test build's fake.
- Every Claude Code update should rerun `[.claude-cli]`: the stream shapes and flags are Claude Code's.
