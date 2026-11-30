# ADR-2323: A usage limit, or a needed sign-in, pauses the iteration with its transaction open

- Status: Accepted (2026-11-29), eng/claude-control-plane (U-20; plan `114-studio-ui-overhaul/05-claude-accounts/PLAN.md`
  §6, OQ5)
- Code: `ai/claude_stream.*` (`classifyInterruption`, `limitWording`, `signInWording`), `ai/claude_usage.*`,
  `ai/claude_session.*` (`closeInputThenEnd`), `ai/agent_task.hpp`
  (`TaskState::Paused`, `TaskPause`), `ai/control_plane.*` (`resumeCurrentTask`, `stopCurrentTask`, `rateLimits`),
  `ai/tool_runner.*` (`hold`, `release`, `takeCutOff`)
- Tests: `tests/unit/test_claude_env.cpp` (classification), `tests/integration/test_claude_control_plane.cpp`

## Context

A Claude subscription has usage windows. When one is spent mid-iteration, Claude Code reports it in the stream (a
`rate_limit_event` whose status is `rejected`, then a `result` with `is_error` and `api_error_status: 429`). The old
loop treated any provider error as a failure and rolled the iteration back. With several accounts, the person can
continue on another one; rolling back would throw away work they may want.

## Decision

1. **What is a pause.** A rejected `rate_limit_event`, a `result` with status 429, an assistant message whose `error`
   is `rate_limit`, or the limit wording ("You've hit your weekly limit", "usage limit") is a usage limit. An assistant
   `error: "authentication_failed"`, a 401, the sign-in wording ("Not logged in", "Login expired") or an
   `api_retry` that cannot get past authentication is a needed sign-in. Any other error result is a failure (rolled
   back, as before). A plain `api_retry` is a note: Claude Code is still trying.
2. **On a pause** the iteration becomes `TaskState::Paused`, not terminal. Its transaction stays open: it belongs to
   the assistant's session, not to the child. The ToolRunner holds: a call that arrives is refused (Busy) and listed
   as cut off. The child's input is closed and it ends. `AgentTask::pause()` says why (`TaskPause`: reason, account,
   Claude Code's own words, `resetsAt` and `rateLimitType` from the last rate_limit_event, the cut-off calls). The
   O2 lock holds, because the transaction is open; one task at a time, so a paused one holds the place.
3. **The person decides.** `resumeCurrentTask()` continues on the plane's current setup (Studio switches the account
   first, with `setClaude`): a new child resumes the transcript by its absolute path and is told "your account changed
   after a usage limit; continue the request" with the cut-off calls. The iteration then commits as one undo, across
   both accounts. `stopCurrentTask(true)` commits what was done; `stopCurrentTask(false)` rolls it back. Cancel on a
   paused task, and quit, are the latter.
4. **Usage per account.** The last `rate_limit_info` per account is kept (`rateLimits()`) and written to
   `<prefs>/claude/usage/<account id>.json` (`ai/claude_usage.*`: a 0600 temporary file renamed over the old one, the
   folder 0700; any credential-shaped field dropped on write and refused on read), as the source of Studio's usage
   meter. (Amended 2026-11-30, eng/claude-cp-followups.)
5. **The child ends.** After a limit closes its input, a child that has not ended within 20 seconds
   (`ClaudeSetup::limitGrace`) gets SIGTERM to its process group, and SIGKILL two seconds later; its own group only,
   Claude Code and the relay it started. (Amended 2026-11-30, eng/claude-cp-followups.)

## Consequences

- No limit ever silently undoes work, and none leaves the project half-changed without the person's say.
- A batch run (`--ai-prompt`) has nobody to resume it: a pause there stops and undoes, exit 7.
- The banner, the account switch and the Paused and Sign-in-needed states in Create are Studio's (114).
