# ADR-2418: the UI reads show tiers from the catalogue, and a values gesture is safe during a show (F-12)

- Status: Accepted (2026-12-08), eng/f12-live-tiers
- Code: `src/ai/tool_api.*` (`LiveShowWhen`, `ToolAnnotations::liveShowWhen` and `liveShowFor`, `withLiveWhen`),
  `src/api/session.cpp` (`Session::livePolicyRefusal`), `src/api/session_tools.cpp` (`transaction.begin`),
  `src/ui/session/tool_id.hpp` (`LiveTier`, `LiveWhen`, `ToolId::tierFor`), `src/ui/session/tool_ids_gen.cpp`,
  `src/ui/session/availability.cpp` (`showGate`), `src/ai/tool_runner.*`.
- Tests: `tests/unit/test_api_live_policy.cpp`, `test_ui_session_client.cpp`, `test_ui_tool_ids.cpp`,
  `test_retired_panels.cpp` (G-7), `tests/integration/test_agent_decisions.cpp`.
- Supersedes: ADR-2264 and ADR-2406's overlay table (`src/ui/session/live_overlay.*`, deleted).

## Context

ADR-2411 (E6) put a `liveShow` tier on every tool and ADR-2412 (E5) put the assistant under the policy, so the engine
decides what a show may run. Studio's own session is still exempt, so the UI kept a second table of its own
(`kLiveTierByName`, thirteen rows) to gate its controls. The plan's F-12 deletes it. Separately, `transaction.begin` was
Paused for both scopes because opening a gesture snapshots the whole document, but a values gesture (ADR-2409) holds a
few numbers and costs under 0.02 ms on Neon Dreams.

## Decision

1. **The UI derives its show tier from the catalogue's `liveShow`.** `tools/gen_api.sh` writes each tool's tier and
   `liveShowWhy` into its generated `ToolId` (`.liveShow`, `.liveShowWhy`), so the tier is a compile-time fact of the
   same registry that the engine enforces. `AvailabilityCache::gate` turns any tier but Safe into the same Busy gate as
   before ("Not during a show: <why>", "Waits for the show to stop"). We chose the generated catalogue field over asking
   the engine for a refusal because Studio's session is exempt from the engine's policy (so the engine never refuses it)
   and because a gate must be known before a call is made, never after one is refused. `live_overlay.{hpp,cpp}`,
   `kLiveTierByName`, `liveOverlay`, `liveTier`, `liveTierWhy` and `gatedDuringShow` are deleted; G-7's retired-symbols
   test searches for them.
2. **A tier may depend on one argument.** The catalogue carries `liveShowWhen`, a list of clauses
   `{argument, equals, liveShow, liveShowWhy?}`. `ToolAnnotations::liveShowFor(args)` returns the first matching clause's
   tier, else the tool's own; `Session::livePolicyRefusal` calls it and names no tool. `transaction.begin` states
   `scope = values` is Safe; every other call to it stays Paused. The generated `ToolId` carries one string clause
   (`.liveWhen`), and `tierFor(value)` and `gate(tool, value)` read it. The generator refuses a clause it cannot express.
3. **A values gesture is allowed during a show**, for Studio and for the assistant. The tools it wraps keep their own
   tiers: `parameter.set` and `parameter.reset` stay Paused, so the assistant's are refused inside the gesture, and
   Studio's own session is exempt as before.
4. **The control plane's pre-write show check is deleted** (`ToolRunner` asked the host before every write). The engine's
   policy is the one check: a BUSY refusal with `details.field == "policy"` holds the request and is listed among its
   refused writes. F-12 removes the show *check* only; the hold is the UX that F-10 shows, so it stays. The Held state itself (`TaskState::Held {show}`, the per-frame `noteShow`, resume after the show, the
   decision card's show stop) is kept: F-10 reads it, and a held request stays held until the person resumes it.

## Disagreements between the old table and the catalogue

None in the tier of any of the 107 tools: the ADR-2411 merge brought them into line. The wording of one reason changed:
a job's reason now ends "and the machine". The catalogue is followed.

## Consequences

One place decides what a show may run, and Studio's own gates cannot drift from it. A control that wants a values
gesture asks `gate(tool::transaction_begin, "values")`. Availability without arguments (the session info's list)
reports `transaction.begin` by its default tier, Paused.
