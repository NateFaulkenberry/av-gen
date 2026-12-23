# Talking to the orchestrator while it works: design

Status: built (ADR-3272). Stage A of the probe is done; stage B, with a real model, is not.
Labels: **[doc]** = the official Claude Code documentation says so (code.claude.com, read 2026-12-23), **[code]** = read
in this repository, **[ran]** = seen in stage A (section 9): the real binary, 2.1.356, against a local scripted server.
No real model has been involved yet, so nothing here says how a model behaves.

## 1. Summary

One Claude Code child per project stays. Three things change:

1. A message sent during a request is written to the child at once, with an id Studio chose. The thread shows
   *Sending*, *Delivered* or *Read* from what the stream says about that id.
2. The agents run in the background, so the orchestrator's own turn ends quickly and it can answer.
3. A request spans many turns. It ends when nothing is outstanding, not at the first `result`.

One transaction, one undo entry, one iteration and one journal outcome per request, as now.

## 2. What the documentation settles

| Question | Answer |
| - | - |
| A user message on stdin mid-turn | Read in the same turn when the running tool calls finish; if the turn ends first, it starts the next turn. `priority: "next"` is the default. **[doc]** |
| `priority: "now"` | With `origin: human` and a `uuid`, running work moves to the background and the message is read in the same turn; if it cannot move, the turn is interrupted. **[doc]** |
| Evidence that a message arrived | `--replay-user-messages` re-emits it (`isReplay: true`, same `uuid`). **[doc]** It comes at pick-up, not on arrival. **[ran]** |
| Evidence that it is queued | A `command_lifecycle` line with the message's id: `queued` at once, then `started`, then `completed` or `cancelled`. **[ran]**; no page we read describes it |
| Evidence that it was read | The first reply after pick-up, and the turn's `result`, list it in `user_message_uuids`. **[doc]** |
| Still unread at a `result` | `queued_turn_count`, for messages sent with `origin: human`. **[doc]** |
| Agents in `-p` | Background is the default, but Claude may choose to wait. `background: true` in the agent's definition prevents that. **[doc]** |
| The `Agent` call in the background | Its `tool_result` comes at once, `tool_use_result.status: "async_launched"`, with `agentId`. The report comes later. **[doc]** |
| How a finished agent wakes the main thread | A notification starts a new turn; its `result` has `origin.kind: "task-notification"`. **[doc]** An agent that ends while a turn runs gives no turn of its own: its report joins the running turn as a `user` line with `isReplay: true` and `origin.runId`. **[ran]** An empty `result` (`num_turns: 0`) came only on resume. |
| Several `result` events | Yes. `usage` is per turn and main thread only, so summing stays right. `modelUsage` and cost are cumulative. **[doc]** |
| The set of live agents | `background_tasks_changed` carries the full set. **[doc]** |
| "Nothing left to do" | `session_state_changed: idle` (`CLAUDE_CODE_EMIT_SESSION_STATE_EVENTS=1`) is withheld while a background agent is live. It can come before or after the `result` **[doc]**; in every run it came last, with no flicker in between **[ran]** |
| Message to a running agent | The `SendMessage` tool, by agent id. **[doc]** |
| Stop one agent | The `TaskStop` tool, by id. **[doc]** |
| Messaging an agent that ended | It resumes: same task id, new `run_id`. **Resumed agents are not blocked by the concurrency limit.** **[doc]** |
| Tools a background agent keeps | Every MCP tool, Read, Glob, Grep, WebSearch, WebFetch: all that our two roles use. **[doc]** |
| SIGINT with background agents | Not documented for `-p`. Everything ends within 0.3 s, exit 0, queued messages `cancelled`. With no turn running there is **no `result` and no agent notice**, only the exit. **[ran]** |

Three side effects of dropping `CLAUDE_CODE_DISABLE_BACKGROUND_TASKS`, and what we do:

- Long MCP calls could move to the background. The pages differ on whether that happens in `-p`, so set
  `CLAUDE_CODE_MCP_AUTO_BACKGROUND_MS=0`. A decision or hold keeps its call open, as today.
- Fork mode is on by default, and a fork carries the orchestrator's tools. Set `CLAUDE_CODE_FORK_SUBAGENT=0`.
- `SendMessage` can also reach **the person's other Claude Code sessions** on the Mac. It is not offered. See section 6.

## 3. The request state machine

The drive keeps facts, all from the stream or from Studio's own writes:

- `turn`: a main-thread turn is running (its `init` line, which every turn has, until its `result`). `init` comes before
  the model has said anything, so a slow model is an open turn, never silence between turns.
- `agents`: runs started and not ended (the ledger, corrected by `background_tasks_changed`).
- `unread`: messages written whose replay line has not come.
- `owed`: runs that ended whose report no turn has taken: cleared by the report's `user` line or by a turn whose
  `origin.runId` is that run.
- `idle`: the last session state was idle, with nothing seen after it.

| State | Meaning | Leaves when |
| - | - | - |
| **Turn** | the orchestrator is answering or working | `result` → Agents, Settling or Closing |
| **Agents** | no turn; at least one agent works | a new turn starts → Turn; last agent ends → Settling |
| **Settling** | no turn, no agent; a report or message is still to be answered, or idle has not been seen | a turn starts → Turn; `owed` and `unread` empty and `idle` → Closing; a backstop (below) → Closing |
| **Closing** | the door is shut to new messages; commit | done |

Rules:

- **Finished** = no turn, no agent, nothing owed, nothing unread, and idle seen after the last `result`. The last
  non-empty main-thread reply is the closing reply.
- **The door.** Closing is entered under the same lock that `deliver` takes. A message is either accepted into this
  request, which then cannot close without it, or refused and kept by Studio to start the next request. There is no gap.
- **Settling's backstops**, not the normal path. Nothing owed or unread and only the idle line missing: 10 s. Otherwise
  **3 minutes** without any line from the child. Measured gaps on a Mac at load 100 or more: agent notice to the next
  turn's `init` at most 0.13 s; `result` to idle at most 0.12 s. Waiting for a slow model or a retry is *Turn*, which has no
  limit here. If a message is still unread, the child's input is closed
  and the child ended *before* the message goes back to Studio's list, so it cannot run twice.
- An agent that never reports is not timed out: agents may work for half an hour. The person sees it working and can stop
  it. (The old 10 s wait after a `result` is gone.) It does end when the child is dead or when `background_tasks_changed` no
  longer lists it (its state is then Stopped, unless a notice says more). A closed relay needs no rule of its own: the list
  and the child's exit cover it. An agent whose end was never told (no notice, never in the list) does not hold the request
  either: `idle` is not said while an agent works (in none of the 43 idle lines of stage A was one alive), so after 10 s of
  idle and silence the request finishes, says that an agent did not report back, and ends the child.
- **As built, at the backstop** the child's input is closed and it is read to its exit. A clean exit means everything queued
  was answered **[ran, closequeued, closeagents]**, so nothing goes back; a message still unread after that is returned.
  A Claude Code that names no messages (no replay line, no `user_message_uuids`) gets there after 10 s instead of 3 minutes,
  and each of its replies answers the oldest message.
- An error `result` on the main thread pauses the whole request, or fails it when nothing was done (ADR-3273), and Studio ends the child. It must do so
  itself: left alone, the agents carry on and each report starts another turn that fails the same way **[ran]**.
  An empty `result`
  (`num_turns: 0`) never replaces the closing text.
- Pausing, parking for a show, Stop and a dead child can happen from any state.

## 4. What each reliance on "one result ends the turn" becomes

| Today **[code]** | Becomes |
| - | - |
| `drive()` leaves its loop at `Result`; `draining` waits 10 s | the state machine above |
| The ledger ends a delegation at the `Agent` call's `tool_result` | `async_launched` keeps it running; an error (over the cap) or `completed` ends it; otherwise `task_notification` does |
| A delegation runs once | still true, as nothing can resume one (section 6). Its end is keyed by `run_id`, and a notice for a run the ledger does not know (after a resume) is ignored |
| `resolve()` joins calls by `parent_tool_use_id` | unchanged. The stream line was read up to 100 ms after the call began; `resolve()` already waits 250 ms |
| `runner.close()` at the result | at Closing only; one transaction from the first change to the end |
| Usage limit pauses at the `result` | at the `result` if a turn runs, at once if none does. All agents stop, as now, and the resume message names them |
| The `result` text is the summary | every turn's reply is shown and journalled; the last is the summary |
| Parked for a show at the result | at Closing, same test |
| Plan approval begins after the result | at Closing. The proposal is not offered while an agent still works |
| `cancelPath` waits for one `result` | waits for the exit (5 s, then the group is killed), since no `result` comes when no turn runs. It closes the ledger's running agents itself |
| `pendingText` is a plan or note | unchanged within a turn |
| `ledger.reset()` per request | unchanged |

Unchanged: Stop's order (cancel, ledger, transaction, interrupt, reap), depth 1, the cap variable, tickets, the
minimum version (2.1.318, newer than every documented feature used here), the weekly guard (it asks before a *new*
request; a mid-run message is not one), idle close (a request with a live agent is active).

A stopped agent's work in Studio: its relay's connection closes, which already cancels that connection's calls,
including a running Blender or Houdini process **[code]**. `TaskStop` ended the agent's server process, in the middle of
a call, within a second **[ran]**. The real relay and its connection are for the implementation's own test.

## 5. Messages

**Sending.** `ControlPlane::deliver(message)` takes text, id and an optional notes briefing. It adds the current-project
block as every message has, and writes one line with `uuid`, `origin: {kind: human}` and `priority: "next"`. The pipe
write must not block a frame: the drive thread, which already reads the child, writes it, with a nonblocking stdin and an
outbox for what the pipe does not take. `client_composed` is set so a message that begins with `/`
or holds `@path` is delivered as typed.

`"now"` is not used: when the running work cannot move, it interrupts the turn, which can cut a change off half-way. The
cost is that a message sent while the orchestrator itself is inside one long tool call waits for that call. With the
long work in agents this should be short.

**What the thread shows** on the person's row, at the place in the conversation where it was sent:

| Word | Evidence |
| - | - |
| Waiting | Studio holds it (paused, a plan waits for approval, or not accepted) |
| Sending | written; nothing back yet |
| Delivered | `command_lifecycle: queued` with its id: Claude Code has it and will read it at the next chance |
| Read | the replay line with its id: it has gone into the conversation |

`queued` came within 10 ms while a call or a turn was running. If a version lacks that line, the row goes from *Sending*
to *Read*; no other word depends on it.

**When it cannot be delivered** it is kept, as today, and sent as the next request:

- Paused: joins the resume message. Plan awaiting approval: the transaction is closed, so it waits for the answer.
- Held for a decision: delivered; the orchestrator may still be inside the call that asked, so it can stay *Delivered*.
- Show running: Send is off, as now.
- Stop, failure or a dead child: unread messages return to the list. After Stop they are not sent on their own. A message
  that was queued when the child was killed was gone after `--resume` **[ran]**, so sending it again does not run it twice.
  A message already *Read* is in the transcript and is never sent again, also when its turn then failed.

**Iterations.** A mid-run message never creates a task, so it is never an iteration. Its reply changes nothing and
`isConversation` reads behaviour, so a status question neither ends nor renumbers the request. A chat turn that is
followed by "now make it blue" becomes an iteration, as the same words do today.

**Notes.** They go with the message, as when idle. This is safe with one addition: today `reopenSentWith(iteration)`
reopens every note of the iteration. A message that comes back unread must reopen only its own notes, so the note record
gains the journal id of the message it went with, `sentMessage` (optional; old journals load and list notes under the first message, as now).

**Journal.** Existing record kinds only: `<iteration>/p<k>` for each message sent mid-run, written once it was read (one
that comes back was never part of the conversation), and `<iteration>/o<k>` for each earlier reply, written once it is known
not to be the closing one (`/o`). Reloaded threads show them in file order.

## 6. Redirecting and stopping one agent

The main thread gets `TaskStop`. **`SendMessage` is not offered to anyone.**

- *Stop one*: `TaskStop`. The others go on. Its finished files and changes stay in the request.
- *Change what a running agent does, or continue one that ended*: stop it if it runs, then a new `Agent` call that says what
  changed and names the files already made. The role text says plainly that this is a restart.
- The stop and the new start must be two steps. Sent together at the cap, the start was refused **[ran]**.

Why not `SendMessage` behind a hook: the hook had to refuse everything when it fails, and it does not. `SendMessage` needs
no permission, so leaving it out of the allowed tools changes nothing, and a hook that exits 0 with broken JSON or no
output lets the call through, even with `onFailure: "block"` **[ran]** (the documentation says broken JSON blocks). The
hook did refuse every wrong address, and did block on a crash, a missing script, a timeout, and a missing, stale or
foreign list. With the tool not offered, there is nothing to guard. `crossSessionInbound: "refuse"` stays, for the other
direction.

Role text (generic) gains: keep turns short and hand long work to agents; answer the person first, from what you know,
then carry on; do not wait or poll for agents, their reports arrive by themselves; report each one as it comes; close
with one reply when all are done; to replace an agent, stop it first and start the new one once the stop has answered.
"Wait for one to finish" stays only for the cap.

## 7. Interface

- Send, Stop, Attach: same places; Send enabled as today.
- Send mid-run delivers instead of queueing. The line "What you send now waits for its next turn" and the row's "waiting
  for the orchestrator's next turn" go, with nothing in their place but the state word. Command help is corrected.
- "N messages waiting for the orchestrator" shows only for messages Studio really holds.
- The orchestrator reads *waiting for agents* only between its turns, *working* during one.

## 8. Fallback

Studio cannot know the child's behaviour before `init`, so this rests on evidence, not on version:

- Agents block anyway (`completed` instead of `async_launched`): the ledger handles both; a message stays *Sending* or
  *Delivered* until the turn frees, then is read. That is today's behaviour, without loss.
- No replay, uuid or idle events: Settling's backstop ends the request; unread messages start the next one.

## 9. Stage A results

Real `claude` 2.1.356, `tests/tools/claude_live_probe.py` against `claude_live_stub.py`. It ran under `sandbox-exec`: only
the stub's port reachable, reads of the person's Claude folder and Keychains refused, writes only in the run folder, all
three checked with separate commands. One process at a time; nothing was left running after any run. Scenario names in
brackets; one or two runs each, so rare orders could still exist.

| # | Answer |
| - | - |
| U1 | **Yes.** All 78 calls made by agents had their `tool_use` line, live, with the right `parent_tool_use_id` and `agent_id`. The line was read between 20 ms before and 100 ms after the call began. |
| U2 | **At pick-up.** On arrival there is a `command_lifecycle: queued` line instead. [midturn, late] |
| U3 | **Yes.** Two messages sent during an 8 s call were read in the same turn when it ended, and that turn's `result` lists them. A message sent while the turn is only answering starts the next turn. [midturn, late] A message during agents' work was answered at once. [status] |
| U4 | Notice, then a turn (`init` … `result` with `origin.runId`), then idle, always last. Two agents ending together gave two turns. [status, together] An agent ending inside a turn is read by that turn, or by one straight after it. [absorb, merge, slowwake] |
| U5 | **Yes.** SIGINT ends agents, their servers and the child in 0.3 s; the queued message is `cancelled` and starts nothing. [sigint, sigintidle] The `interrupt` request with `cancel_queued` stops both agents and the queue and keeps the session; not needed. [interrupt] |
| U6 | **Yes.** Status `stopped`; the server process goes within a second; the other agent finishes normally. [stopone] |
| U7 | It reaches a running agent [steer], but the hook does not fail closed. **Not used**, see section 6. [refuse, hook-*, strict-*] |
| U8 | **Yes**, the third start is refused with an error `tool_result`, and no `task_started`. [cap, replace] Agents are not offered the `Agent` tool. |
| U9 | An error line with `error: "rate_limit"` from that agent, then a notice with `status: "failed"` that names HTTP 429; the other work goes on. [rate] On the main thread, `api_retry` lines and an error `result`; the agents go on. [mainrate] The plan's own limit message was not simulated. |
| U10 | Resume gives one `stopped` notice per lost agent, without `run_id`, and an empty `result` with `num_turns: 0`; then the new message is answered normally. The model is told which agents were lost. [resume] |
| U11 | Does a real model answer briefly, not poll, and close properly? Open: stage B. |

Also seen: a message that begins with `/help @file` arrives as typed [slash]; a message to an agent that ends meanwhile
starts it again under a new `run_id` [steerlate], one more reason not to use it.

## 10. Stage B

**Stage B: real account**, once it is cleared to run. Haiku for all roles, low effort, temp folder,
the fake MCP server. Three runs, each with a turn cap and a 3-minute limit:

1. Two agents with slow pings. "How is it going?" at 10 s. Expect a prompt answer, both reports, one closing reply.
2. Two agents. "Stop the art one, let the other finish."
3. One agent. A change of direction for it mid-run (stop, then restart).

I will report the count and the tokens from the `result` events after run 1, before runs 2 and 3.

## 11. Tests, then build order

The fake learns: background launch, notification turns, a report that joins a running turn, lifecycle and replay lines,
uuids, idle, `TaskStop`, a second message read mid-turn, SIGINT without a `result`, and the old blocking behaviour
behind a script key. Tests, each shown failing on the old code first where
the old code can run them:

- a message mid-run is read before the agent ends; the task count stays 1; one transaction, one undo
- two results do not end the request; it ends after the last report; nothing commits in between
- the door: a message at the instant of closing is in this request or the next, never both or neither (repeated)
- Stop with two background agents: no process left, everything rolled back, unread message back in the list
- limit on the main thread; limit in an agent with no turn running; resume names the stopped agents
- stop one agent: its running art process ends, the other's calls and labels stay right
- a slow turn start: an agent ends, the next turn takes longer than 10 s to say anything, and the request does not end
- the child dies, or a relay closes with no notice: the agent ends
- a mid-run message's tokens are counted in the request's total
- over-cap start refused
- notes: sent mid-run, returned unread, settled at Done; old journals load unchanged
- E2E with real input: type and Send mid-run and see the state words change; Stop from there;
  `regress.stop-while-agent-works` updated, since it asserts today's queueing

Order: probe script, probes, fake, then stream and ledger, session writer, drive, model and journal, UI, role text and
ADR-3272.

## 12. A person's own edits during a request

Not changed here. While a request holds the document, Studio refuses the person's edits in the panels and the viewport, and
undo. What can still get in are the live rides: Perform's controls, MIDI and OSC, and a stem's gain.

Run on the code before this change, with Perform's gain ridden from 0 to -6 dB while the request's transaction was open:

- **Stop** put the gain back to 0. The person's move was lost, with no undo entry for it.
- **A finished request** kept -6, but inside the request's one undo entry: undoing the request put the gain back to 0.

MIDI, OSC and a stem's gain were not run. A request can stay open longer now, so this can happen more often.

## 13. Tokens

A mid-run message is not asked about by the weekly guard; its cost is counted. `result.usage` is per turn, so the request's
total is the sum over all its results, plus the agents' own. In four runs that sum matched what the stub had served the
main thread. A stopped agent's notice carries no usage, so its tokens must come from its own lines.
