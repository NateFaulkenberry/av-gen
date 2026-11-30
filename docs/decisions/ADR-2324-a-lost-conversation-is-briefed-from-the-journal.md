# ADR-2324: A conversation whose transcript is lost is restarted, briefed from the journal

- Status: Accepted (2026-11-30), eng/claude-cp-followups (U-20 follow-up; plan `114-studio-ui-overhaul/05-claude-accounts/PLAN.md`
  §4 (b), OQ6, R1)
- Code: `ai/claude_session.*` (`setConversation(id, existing)`, `markEstablished`, `transcriptLost`), `ai/control_plane.*`
  (`setPrimer`, `ClaudeConversation::summarised` and `replaced`), `ai/agent_task.hpp` (`AgentTask::contextSummarised`),
  `app/workspace_journal.*` (`journalPrimer`), `ui/workspace/create_logic.cpp` (installs the journal's primer)
- Tests: `tests/integration/test_claude_control_plane.cpp` `[oq6]`, `tests/unit/test_workspace_journal.cpp` (the
  primer), `tests/unit/test_create_logic.cpp` (end to end through Create's journal); the fake `claude` refuses a
  transcript with no readable line, as Claude Code does

## Context

Studio resumes a project's Claude Code conversation by its transcript's absolute path (ADR-2322). The transcript lives
in Studio's preferences, not in the project (OQ6), so it can be missing: the project was opened on another machine,
the transcript was deleted, the preferences were reset. Claude Code can also refuse a transcript it cannot read, and a
transcript with thinking blocks signed under another account may be refused (R1, pending the owner's probe). The
journal travels with the project and records every request and its outcome.

## Decision

1. **When.** A conversation is *established* once the journal named it or one of its launches reached its init line.
   Before a launch, an established conversation with no transcript anywhere (the one last used, the shared store,
   the account folder) is lost. After a `--resume` launch, a child that exits before its init line (Claude Code
   refused the resume) is lost too, and the message is sent again once, to a new session.
2. **What.** A new session id is started, and its first user message is the brief and then the request. The brief is
   the primer Studio installed (`ControlPlane::setPrimer`); Create installs `app::journalPrimer` over the project's
   journal: each iteration's request and outcome (state, rolled back, summary, error, up to twelve changed targets),
   oldest first, capped at 8000 bytes with the oldest dropped first. With no primer, the plane's own history this run.
   The brief is introduced as a summary, "not verbatim".
3. **Told, not hidden.** The task is marked (`AgentTask::contextSummarised()`) with a "Context carried as a summary"
   activity, and the conversation (`ClaudeConversation::summarised`, `replaced` = the lost session id), so Studio's
   banner can say the earlier context came across as a summary. The new session id bumps the conversation's
   generation, so Create writes a new `session` record to the journal and a reopened project continues the new one.

## Consequences

- A project always has a working conversation; what it loses is verbatim context, and the person is told.
- The brief costs up to about 2000 tokens once, on the new session's first message.
- If the owner's probe shows cross-account resume with thinking blocks is refused (R1), this is the path that handles
  it, without a separate mechanism.
