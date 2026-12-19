# ADR-3082: A model or effort change applies on the next message, and the chat says so once

Status: accepted

## Context

The owner asked whether a model or effort changed mid-session in Settings is actually applied, and for a message in the
chat when it is. Checked on main: Settings saves the choice at once (`applyClaudeSettings`), and
`ControlPlane::ensureClaude`, which runs when a message starts a turn, compares the session's model, effort and the
agents' models and efforts with the settings and, when one differs, stops the old Claude Code child and starts a new one
resumed from the same conversation (`--resume`). A turn that is running is never touched: one task runs at a time, and a
message sent meanwhile waits for the next turn. Two gaps: a run with the fake Claude (`--ai-script`) ignored the model and
effort entirely, so nothing could prove the above; and nothing told the person.

## Decision

The change takes effect on the next message, never sooner and never later: nothing restarts while a turn runs. When that
message's turn starts a new session because the model or effort differs, the control plane notes what changed
(`configChangeNotices`) and the thread shows one status row after the person's message, before what the turn did:
"Model: Opus -> Sonnet", "Effort: High -> Medium", "Engine agent model: ...". Names are Settings' own ("Extra high",
"Default" for none). It is shown once per real change and never at startup (the first session has nothing to differ
from). The fake-Claude run now takes the model and effort from Settings so the launch arguments can be tested.

## Consequences

Studio E2E `regress.model-switch-next-message` and `regress.model-switch-mid-turn` cover the launch arguments, `--resume`
of the same conversation, the untouched running turn and the single notice.
