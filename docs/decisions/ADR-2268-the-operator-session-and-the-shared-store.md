# ADR-2268: The operator session beside the assistant's, and the shared store

- Status: Accepted (2026-11-27), ui/114-shell (Studio UI overhaul, Phase B M1; plan `114-studio-ui-overhaul/03-phase-a/PHASE-A-PLAN.md`)
- Code: `ui/session/operator_session.*`, `ui/studio/store.*`, `app/application.*` (`initOperatorSession`, `serviceOperatorSession`)

## Context

Decision O1: the person's session and the assistant's are separate (one explicit transaction each; one job table
each) and share one undo history. Plan section 7.2 ratified the store's slices.

## Decision

1. Studio creates `avgen-studio-ui` (`ClientKind::Studio`, live policy) on its EngineHost beside the assistant's, with
   an `EditHistoryTransactionSink` over the same `EditSystem`. Writes: the open project's folder and `~/Documents/AV Gen`
   (named as a root, created on first use). Reads: the assistant's read roots. Dialog-chosen folders wait for U-2.
2. Each frame, after the host queue is pumped: the client's `beginFrame`, the poller, the store (`applyInfo`, the
   engine's project generation), the job feed. Torn down before the control plane.
3. `StudioStore`: session, show, jobs, availability, notifications, workspace (the one `SceneSelection` and
   `InspectedSubject`, reset when the project generation moves), agents and prefs; data and update functions only.

## Consequences

- One undo history across the person and the agents; panels read one store.

## Revisit triggers

- U-1 (write lease) and U-2 (dialog grants) landing in the engine.

## Amendment (Phase C1, 2026-12-06): the one-writer guard

While an agent task can change the project, the person's own edits are refused. This is Studio's side of plan rule W1
(orchestrator decision O2) and stands in for the engine's write lease (U-1) until Phase F.

- **The store carries the task's phase.** `AgentTask` gains `phase` (Working, Paused, Held, Deciding), `step` (the
  newest tool the task started) and `holdsWriter()` (`!finished && phase != Deciding`). `AgentsSlice::writer()` is the
  first task that holds it. Working is the default, so a projection that says nothing, or a state this build does not
  know, keeps the guard on. A task with a plan waiting for the person has changed nothing and does not hold the writer;
  Paused and Held keep their transaction open and do. Create's projection (`agentsProjection`) fills the fields from
  the task; the state's words are never parsed.
- **One decision, `ui/studio/write_guard.{hpp,cpp}`.** `decide(EditSource, AgentsSlice)` is pure: the sources that write
  (slider, inspector field, gizmo, undo and redo, edit commands, timeline, a mutating Session call) are refused with
  "Claude is working. Press Stop in Create to edit." (or the paused and held wording); reading, navigating, selecting, scrubbing, view
  changes, Save and Stop are never refused.
- **Where it is enforced**, each place asking the same `writerRefusal`: `EditSystem::execute` (Undo, Redo, Cut, Paste,
  Duplicate, Delete, and so `jumpTo`; the menu gate says why); `SessionClient::call` (a `mutatesProject` tool completes
  at once as `BUSY {field: "writer"}` and never reaches the engine); the legacy panels (`ControlPanel::writeLocked`
  draws the editing panels disabled; the transport, Performance, Analysis, Live, MIDI, Help, Settings, AI and Director
  stay live); the viewport editor (`editor.readOnly`: no gizmo, placement, brush or tool keys, picking stays).
  Application raises one warning notice per refused attempt. (A banner with Stop on every workspace was tried and removed on 2026-12-07: it appeared and vanished with each task and moved the whole window. The status bar's agent item and Create's Stop (the composer's Send button while an iteration runs) cover it.)

Not covered, listed in the C1 report: the Director panel's own Apply, the Live and MIDI performer controls (not project
edits), writes that bypass the edit system and the Session client (a legacy panel's direct engine call is covered only
by its panel being disabled), and the assistant's own session (it is the writer). Revisit with U-1.
