# ADR-3273: An error part-way is a pause, not a rollback

Status: accepted. Amends the rule that a Claude Code failure rolls the request back, and builds on ADR-3272.

## Context

A request is now many turns with agents in the background, and can hold hours of work. Any turn that ended with an error, a one-off
API failure in a short answer included, undid all of it. So did the death of the child process.

## Decision

- An error `result` that is neither a usage limit nor a sign-in, the child's death part-way, and a resume that cannot start Claude Code,
  **pause** the request (`TaskPause::Reason::Error`) when it has something to keep: its transaction is open, or it has started an
  agent (whose files stay on disk either way).
- It is the usage limit's pause in every other respect: the transaction stays open, running agents end and are named in the resume
  message, unread messages go back to the person, and words that were read without an answer are quoted.
- The person chooses, on one banner that says what went wrong and that the work is kept: **Resume**, **Stop and keep changes**, **Stop
  and undo the iteration**. All three are always drawn. During a show only keeping is enabled.
- Resume goes on with the same account. Another error pauses again. Nothing is retried by itself (Claude Code has made its own retries
  before it reports an error).

## Where a rollback stays

- Nothing changed and no agent started, which includes a Claude Code that never started, is not signed in at all, or is too old, on a first
  launch: the request fails, and there is nothing to undo.
- The person's Stop.
- Leaving Studio while paused, as at a usage limit: the transaction is the session's, so the request is undone. New, Open and Close project
  are refused while a request is paused, as at a usage limit.
- A batch run (`--ai-prompt`): nobody is there to resume it, so a pause is stopped and undone, as at a usage limit.

## Consequences

- An error keeps the document held until the person chooses.
- A project left paused overnight and then quit loses the work, as at a usage limit.

Tests: `[adr3273]` in `avgen_tests`; Studio E2E `regress.error-pauses`.
