# ADR-2652: an assistant run has no time, tool-call or turn cap

Status: accepted

## Context

The owner hit "Time budget reached: stopped after 1200s" on a very simple task. AV Agent puts no time, turn or tool-call
cap on a Claude run; the person stops it with Stop. AV Gen had `TaskLimits`: 300 s (1200 s with the art agent), 64 tool
calls (120 with agents) and 25 turns (`--max-turns`), enforced by the ToolRunner and the ControlPlane, a `limits` block in
Settings, `maxTurns` 30/40 in the agents' definitions, and the `--ai-prompt` batch's deadline derived from the time cap.

## Decision

All removed: `TaskLimits`, `ControlPlane::setLimits/limits`, the runner's cap refusal and budget handler, the wall-clock
check and its interrupt, `--max-turns`, the agents' `maxTurns`, `AssistantLimits` and the settings file's `limits` (an
older file's `limits` key is read and ignored), and the batch deadline. Kept: Stop, the usage-limit pause and resume, the
90% weekly guard and all usage accounting.

## Consequences

A long art or Blender run is never cut by Studio. Timers that remain on the agent path, none of which ends a run: Stop's
5 s exit wait, the 10 s wait for an agent's report after the orchestrator's `result` (it then stops that agent; the run
itself has already answered), the idle close of a child with no task, shutdown waits, and the art lane's 5-minute
timeout for one Blender call (that call fails with an error the agent reads; the run continues).
