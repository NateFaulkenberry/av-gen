# ADR-2261: Studio calls the engine through one SessionClient, with generated tool ids

- Status: Accepted (2026-11-27), ui/114-shell (Studio UI overhaul, Phase B M1; plan `114-studio-ui-overhaul/03-phase-a/PHASE-A-PLAN.md`)
- Code: `ui/session/session_client.*`, `tool_id.hpp`, `tool_ids.gen.hpp`, `tool_ids_gen.*`, `api_level.hpp`, `app/main.cpp` (`--describe-ui`), `tools/gen_api.sh`

## Context

Owner decision D1 makes every new Studio panel a Session client on Studio's in-process EngineHost. Without one
access layer, each panel would spell tool names, choose its own threading and block the frame on whatever it called.

## Decision

1. **One `SessionClient`** is the only caller of `api::Session` for the new panels. A call is routed from the
   catalogue's annotations: `read` and `instant` tools that are not `expensive` or a known heavy read (whole-document
   and whole-catalogue reads), plus the cheap session tools (`transaction.*`, the time policy), run **inline** while
   the frame's 2 ms budget lasts, measured; past it they are **carried** to the next frame, in order (while anything
   is carried, new immediate calls join the carry). Everything else goes to **one call-runner thread**, whose
   `Session::call` queues onto the host queue the frame pumps; results land on a completion queue drained by
   `beginFrame`. Panels hold a `CallHandle` and never block. Identical in-flight reads share one call. `job.wait` is
   refused without reaching the engine. Calls are counted per tool per frame.
2. **Tool ids are generated.** `avgen --describe-ui` writes `src/ui/session/tool_ids.gen.hpp` from the same registry
   `--describe all` uses; `tools/gen_api.sh` runs both. A misspelt or retired tool is a compile error, and a CPU test
   fails while the header is stale.
3. **The API level is checked.** The UI accepts level 2 only (`kUiApiLevels`); level 3 is added in its own merge
   commit, with the views it changes. Another level gets a blocking banner (M2).

## Consequences

- A gesture's calls are forced inline (they must run in order, now) and count against the budget.
- Ordering between inline and runner calls is not guaranteed; a panel that needs it uses one route.

## Revisit triggers

- Engine change notifications (E16) or a host-scoped job list (U-10): the poller and the job adapters shrink, the client does not change.

## Amendment (Phase C1, 2026-12-06): the write gate

`SessionClient::setWriteGate` takes a function returning a reason (empty: free). While it returns one, a tool that
changes the project (`ToolId::mutatesProject`) is refused in `call` with `BUSY {field: "writer"}`: the handle is done at
once, `onDone` runs, the engine never sees it, and `refusedWrites()` counts it. Reads, jobs and the session tools are
not the gate's. The decision is `ui/studio/write_guard.hpp` (ADR-2268's amendment).
