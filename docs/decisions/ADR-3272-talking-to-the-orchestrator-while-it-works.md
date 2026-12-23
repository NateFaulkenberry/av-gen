# ADR-3272: Talking to the orchestrator while it works

Status: accepted. Amends ADR-2413 (agents ran in the foreground) and ADR-3164 (Send during a request held the words).

## Context

A request was one turn of the Claude Code child: the orchestrator started its agents, waited for them, and the first `result`
ended the request. A message sent meanwhile waited in Studio until then, often for many minutes, so the person could not ask how
it went, correct it, or stop one agent.

## Decision

- **Agents run in the background.** Their definitions say so. The orchestrator's turn ends when it has started them; each report
  starts or joins a later turn.
- **A request is finished when nothing is outstanding**, not at a `result`: no turn runs, no agent runs, every report and every
  message has been read, and the child says it is idle. `ai::RequestFlow` decides it from the stream alone. A missing idle line is
  waited for 10 s, a missing report or message 3 minutes without a turn; a running turn or agent has no limit. It stays one
  transaction, one undo entry, one iteration and one task.
- **`ControlPlane::deliver`** writes a message into the running request, with the open notes. It is accepted under the lock that
  closes the request, so it is in this request or in the next, never both or neither. The row says Sending, Delivered or Read from
  what the stream says about the message's id. "Delivered" rests on an undocumented line (`command_lifecycle`) and nothing else
  does: without it the row goes from Sending to Read.
- **What was not read comes back.** After Stop, a failure or an exit, unread messages return to the held list with their notes open
  again. A read one is never sent as a message twice. Paused, or with a plan waiting, Studio holds the words as before.
- **A held message goes with its notes.** However a message leaves the held list (into the running request, as the next one by itself,
  or with Send), every note open at that moment goes with it, as with Send, and is marked sent with that message or iteration. When
  several go one by one the notes go with the first, so nothing is read before them. Refused: the words stay held and the notes open.
  While a note's words are being typed what is held waits. What only the workspace knows of the notes is asked at that moment
  (`CreateModel::Host`).
- **A usage limit** ends the agents and the child, on the main thread or in an agent. The child's last lines are read first, so a message
  it picked up in that moment counts as read. The resume, on this account or another, names the agents that were stopped and
  quotes the person's words that were read and may have had no answer; unread ones are delivered as messages.
- **Redirecting an agent is a stop and a new start**, in separate steps, keeping its finished files. The orchestrator gets `TaskStop`
  when it has agents. `SendMessage` is not offered: it also reaches the person's other sessions, and a hook in front of it does
  not fail closed. The child refuses messages from other sessions (`crossSessionInbound: "refuse"`).
- **The child's environment**: `CLAUDE_CODE_DISABLE_BACKGROUND_TASKS` goes; session state events on, automatic backgrounding of MCP
  calls off, fork mode off.
- **The journal** gains `<iteration>/p<k>` for messages read mid-request and `<iteration>/o<k>` for replies before the closing one, and a
  note's `sentMessage`. Older journals read as before.

## Consequences

- A message sent during the orchestrator's own long step is read when that step ends.
- A Claude Code that runs agents in the foreground, or lacks these lines, still finishes requests and loses no message; it answers
  when its turn ends.
- A request can stay open longer, and with it the hold on the document.
- How a real model uses this (short answers, no polling, one closing reply) has not been measured.

Design, probe results and the evidence per claim: `docs/live-chat/01-design.md`. Tests: `[livechat]` in `avgen_tests`; Studio E2E
`regress.stop-while-agent-works`, `regress.message-while-orchestrator-speaks`.
