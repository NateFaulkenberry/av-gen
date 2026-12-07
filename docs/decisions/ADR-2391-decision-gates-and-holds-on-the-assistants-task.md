# ADR-2391: A task can be Held, for a decision or a show; the engine's refusals the person must settle become decisions

- Status: Accepted (2026-12-06), eng/113-u4-decisions (engine item U-4; Studio UI plan sections 5.2, 10 and 11, Phase C1;
  the C1 gate note). The coordinator-reviewable choices are marked **[review]**.
- Supersedes: nothing. Builds on ADR-2153/2320 (the assistant's session and its client kind), ADR-2167/2176 (the show),
  ADR-2171 (`ifDirty`/`ifExists`, Q5), ADR-2321 (the attach endpoint), U-20 (the Claude Code control plane and its Paused state).
- Code: `ai/agent_task.*` (`TaskState::Held`, `TaskHold`, `Decision`, `DecisionRecord`, `ActivityKind::Hold`/`Decision`),
  `ai/tool_runner.*` (the hold, the gate, the wait), `ai/control_plane.*` (the show check per frame, `answerDecision`,
  resume and stop from a hold), `api/session.*` (`session.info.assistant`), `api/attach_endpoint.*`
  (`offerProjectLifecycle`), `ai/claude_session.*`.
- Tests: `tests/integration/test_agent_decisions.cpp` (the CPU suite; the fake `claude`, the real relay, endpoint and runner).

## Context

The Studio UI plan wants "decision cards" (plan approval, discarding unsaved work, destructive edits, show holds) through
one control-plane gate, and Phase C's acceptance demo says: "Open an output window mid-task: the task goes to Held, with
a card" and "The agent's attempt to open another project on a dirty project produces the Save / Discard card". Before
this, `TaskState` had AwaitingApproval (a Director plan) and Paused (a usage limit), `src/ai` had no show check at all
(the assistant is exempt from the live policy until E5, ADR-2320), a refusal such as `ifDirty` reached the model as a bare
error, and the lifecycle tools were never offered to the assistant. Q5 made the engine's defaults safe (refuse); this
makes the refusal a question the person can answer.

## Decision

1. **`TaskState::Held`.** A running task (Preparing, WaitingForModel, ExecutingTools) is Held for a reason
   (`TaskHold::Reason`): `decision` (the engine needs the person's choice) or `show` (an audience output, a share or
   performance mode is on: ADR-2176's definition; the transport playing is not one). Both can hold at once; the card shown
   is the decision's. Held is not Paused: Paused is the account's (a usage limit), Held is the project's. Neither is terminal.

       Preparing -> WaitingForModel <-> ExecutingTools -> Validating -> Completed
                           |   ^                 |  ^
                           |   | answer / resume |  | decision raised by a call; show opens
                           v   |                 v  |
                           Held ---- Stop ---> (keep: Completed | undo: Cancelled)
         Held(decision): the call waits on the runner, no timeout; the answer is applied; the task goes on
         Held(show): writes refused; show ends -> still Held (showEnded); the person resumes -> goes on

2. **While Held, nothing writes.** A call whose tool is not read-only is refused at once, before it queues: `BUSY`,
   `details {field: "hold", reason: "decision" | "show", decision | reasons, showEnded}`, with a recovery that tells the
   model to make no more changes and to say what it was about to do. Reads still run. (A call already running when the show
   opens finishes: the engine cannot take it back; the next write is the one that is held.) No new error code.

3. **The show check** is the control plane's, as O8 says, until E5 moves it into the engine's own live policy:
   `ControlPlane::pump()` (once per frame, host thread) reads the host's `ShowState` and tells the runner; the runner also
   asks the host (`Session::onHost`) before every write, so a write never races a stale frame. A show that starts holds the
   task; the show ending **does not resume it [review]**: it stays Held with `showEnded` until `resumeCurrentTask()`, which
   refuses (false) while the show still runs. A person who wants the assistant back during a show has no override: the
   conservative choice (hold, never write into an audience's picture).
   - If the model's turn ends while its writes were held and some were refused, the iteration is **parked**: not committed,
     not done. `resumeCurrentTask()` then sends the model one message saying the show ended and listing the refused calls,
     in the same Claude session (as a Paused resume does). If no write was refused, the iteration commits as usual (a
     commit is an undo-history entry, not a write to the picture).
   - Time spent Held is **not spent from the time budget** (the runner's and the plane's both subtract
     `ToolRunner::heldSeconds()`): a decision is timeout-free by contract.

4. **The transaction across a hold.** One transaction per iteration is unchanged. A hold neither commits nor rolls back: the
   transaction stays open, as Paused does, and the iteration is still one undo when it ends. **Stop from a hold** (works
   from every hold, mid-turn or parked): `stopCurrentTask(true)` keeps what was done (commit; the task is Completed with
   "Stopped, changes kept"), `stopCurrentTask(false)` or `cancelCurrentTask()` undoes it (roll back; Cancelled). The undo
   during a show rewrites the world, so the UI warns ("the audience may see a stall", plan section 5.2); the engine does it
   when asked.

5. **Decisions.** `Decision {id "<task>/d<n>", kind, prompt, options[{id,label,destructive}], default, tool, subject}`.
   Kinds: `save_discard_cancel` (options `save`, `discard` (destructive), `cancel`; default `cancel`) and `yes_no`
   (`yes`, `no`; default `no`). **The default is never a destructive option, and nothing is applied on timeout, because
   there is none.** The runner raises a decision in three places, all on the call's own path (`ToolRunner::callGated`):
   - **a tool refusal the person must settle:** `FAILED_PRECONDITION` with `details.dirty` (every `ifDirty` refusal) becomes
     a `save_discard_cancel`; `CONFLICT` with `details.field == "ifExists"` becomes a `yes_no` ("replace it?", or for
     `asset.import` "import it beside the old one?"). The refused call waits on the runner's worker. The answer is applied:
     `save` runs `project.save` and retries; `discard` retries with `ifDirty: "discard"`; `yes` retries with
     `ifExists: "overwrite"` (`"version"` for `asset.import`); `cancel`/`no`/Stop refuse the call to the model as
     `PERMISSION_DENIED` (`details {field: "decision", decision, answer}`, "do not retry it"). A call can need two answers in
     a row (a project that exists and has unsaved work); each is asked.
   - **a destructive tool the transaction cannot undo** (`destructive && !undoable`, outside the `project` domain: today
     `audio.remove_stem`) is asked before it runs, as a `yes_no` **[review]**. Destructive tools that are undoable (a track,
     a route, a world) are not: Stop and Cmd+Z undo them.
   - the generic `yes_no` is the runner's mechanism; there is no model-callable "ask the person" tool yet
     **[review]** (the model must never answer its own question, and a new tool is a catalogue change; revisit with the UI).
   An answer that arrives while a show is on does not write: the call is refused as held (`reason: show`), the decision is
   recorded as not applied ("not applied: a show is running"). **[review]**

6. **Answering.** `ControlPlane::answerDecision(id, option, *why)` (main thread; any thread works). False, with `why`, for an
   id that is not the open one or an option the decision does not offer. There is no tool to answer: the assistant's session
   must not answer itself, and Studio talks to the plane directly. The open decision is `ControlPlane::pendingDecision()`.

7. **The project lifecycle stays the person's by default [review].** Plan J7: the workspace agents get no lifecycle tools.
   `ControlPlane::setAgentMayChangeProject(true)` (default false; applies to the next message) offers the five tools
   (`project.create|open|close|save|save_as`) to the assistant through `AttachOptions::offerProjectLifecycle`, so the Save /
   Discard card is reachable when the owner or the Studio setting allows it. `attachOffersTool(tool, lifecycle = false)`
   keeps `transaction.*` and the performance-mode setter never offered.

8. **Visible to a client, and in the journal.**
   - `session.info` gains `assistant`: null with no task, else `{task {id, state, prompt}, held, hold {reason, decision,
     show {reasons[], ended}, refused[], since}, decision}`. The host reports it through `Host::assistantInfo()`
     (`LocalHost::setAssistantInfo`, installed by the plane).
   - `AgentTask::hold()`, `AgentTask::decisions()` (closed ones, as `DecisionRecord {decision, task, answer, answeredBy
     (person|stop|engine), applied, note, raisedAt, answeredAt}`), the activity stream (`ActivityKind::Hold` and `Decision`,
     carrying `data`: raised, answered, show started, show ended, resumed, parked).
   - `ControlPlane::setDecisionSink(fn)` is called with every closed `DecisionRecord`. The Create journal appends it as a
     `{"v":1,"type":"decision",...}` line (an unknown type to older readers, which skip it); that write is the UI slice's,
     with the rest of the journal (U-8 is changing it).

## Consequences

- Studio's decision card and show-hold card have everything they need: `TaskState::Held` plus `hold()`; the options, labels
  and default; `answerDecision`, `resumeCurrentTask`, `stopCurrentTask(keep)`. The legacy AI panel does not draw a card
  (a Held task there can still be stopped).
- **Claude Code's MCP tool timeout (checked against code.claude.com/docs/en/mcp and the installed 2.1.330 binary).** A held
  decision keeps one stdio `tools/call` open. The hard limit, `MCP_TOOL_TIMEOUT` (per-server `timeout` in mcp.json overrides
  it), defaults to about 28 hours: a hold is not cut by it. But a stdio call with no answer and no progress for **30
  minutes is aborted** by the idle timeout, which `CLAUDE_CODE_MCP_TOOL_IDLE_TIMEOUT` (milliseconds; `0` disables) sets.
  Studio now passes `CLAUDE_CODE_MCP_TOOL_IDLE_TIMEOUT=0` in the child's environment (`claude_env::accountEnvironment`,
  the assistant's session overload, after the scrub; asserted in `test_claude_session_env.cpp`). The 28-hour hard limit is
  left alone: a decision open for longer than that returns an error to the model and stays answerable (refused as stopped).
- A discarded or saved-away project replaces the session's project while the iteration's transaction is open; that
  transaction's rollback then restores nothing of the old project. The lifecycle tools being opt-in contains this; a
  decision does not change it.
- `TaskOutcome` and `affected` are untouched (U-8 owns them); the journal's `outcome` record is unchanged.

## Rejected alternatives

- **Resume on the show's end.** The plan says to stay held until the user resumes, and an audience is the worst place for an
  agent to start writing again. Rejected.
- **A model-callable `assistant.ask` tool for the generic yes/no.** Useful, but a new catalogue entry and a contract question
  (what may the model ask, how often) that the owner has not asked for. The yes/no kind exists, with two producers.
- **Decisions answered over the tool API.** The assistant's own session would be able to answer; and Studio does not use a
  tool to talk to its own control plane.
- **Auto-answer after a timeout.** The contract is timeout-free; a default that discards is exactly what Q5 removed.
- **Refusing reads while Held.** The model can still look, which keeps its report honest; only writes are held.

## Revisit triggers

E5 (ADR-2412: the engine's live policy now covers the assistant) lets F-12 remove the control-plane show check; U-1 (the write lease) overlaps the
"one writer" rule; a Claude Code release that changes these two settings; the UI deciding it wants the model to ask.
