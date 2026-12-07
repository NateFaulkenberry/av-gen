# ADR-2411: a per-tool live policy in the catalogue (E6)

- Status: Accepted (2026-12-07), eng/live-policy-e6-e5
- Code: `src/ai/tool_api.*` (`LiveShow`, `ToolAnnotations::liveShow` and `liveShowWhy`, `withLive`),
  `src/ai/engine_tools.cpp`, `director_tools.cpp`, `src/api/{session,document,render,view}_tools.cpp` (each tool's tier),
  `src/api/session.cpp` (`Session::livePolicyRefusal`).
- Tests: `tests/unit/test_api_live_policy.cpp`.

## Context

A live host refused a show-time call by three rules in `Session::livePolicyRefusal` (the structural and job classes, the
non-read project calls, and a two-name list `kLiveRefusedByName`), and the Studio UI kept a second table of its own
(`kLiveTierByName`, ADR-2264/2398) with a third tier the engine did not know: calls that change the picture and cost a
whole-document snapshot until E40. Two tables decided one question, and the engine's did not agree with the UI's.

## Decision

Every tool in the catalogue states `liveShow`, one of three tiers, and `liveShowWhy` for the two that hold it back. The
catalogue (`schemas/tool-catalogue.json`, `docs/api/tools.md`) publishes both.

| Tier | Meaning |
|---|---|
| `safe` | never stalls a frame: reads, play and pause, closing a gesture, cancelling a job, the transport policy |
| `paused` | changes the picture and costs a whole-document snapshot until E40 lands; allowed during a show again once values-only gestures measure under 2 ms |
| `never` | structural, job, project lifecycle, seek, import, and the reads that serialise the whole document |

There is no derived default. The registration helpers state a tier for the common shapes (`readOnly()` safe, `mutating()`
paused, `sessionWrite()` never, a structural or job class never); a tool built by hand states its own, and a tool with
none is held back as `never` and fails the sweep test. `tests/unit/test_api_live_policy.cpp` pins every non-safe tool by
name, fails when a tool has no tier, and fails when a tool that changes something is `safe` without being named in the
test's allow list.

`Session::livePolicyRefusal` reads the tier. While `HostPolicy::Live` and a show is running, a `paused` or `never` call
from any client other than Studio's own is refused BUSY (`details.liveShow` says which, `details.retryAfterMs` when the
show's end is known); it is never queued. `kLiveRefusedByName` is deleted, with no shim.

The tiers match the UI's interim table tool for tool; the table is deleted by F-12.

## Consequences

An external client (MCP, JSON-RPC, CLI) can no longer edit parameters, the camera or the environment during a show: this
is the owner's decision 3 (2026-12-07), until E40. Studio's own operator session stays exempt (the UI gates its own
controls). E5 (ADR-2412) puts the assistant under the policy.

## Merge notes

Two branches that were not on main when this landed touch the same code:

- `eng/e1-project-patch` (ADR-2397) changes the signature to `livePolicyRefusal(tool, const json* args)` and adds a
  `document.patch {document: project}` refusal that applies to Studio's own sessions too. Keep its argument-dependent rule
  ahead of the tier check.
- `eng/single-key-e40` (ADR-2409) adds `sequencer.move_key` and `sequencer.delete_key` to the deleted
  `kLiveRefusedByName`. Give both `LiveShow::Never` (with a `liveShowWhy`) where they are registered, and add them to
  `kHeldDuringShow` in `tests/unit/test_api_live_policy.cpp`.
