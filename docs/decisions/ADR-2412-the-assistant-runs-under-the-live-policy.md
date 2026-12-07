# ADR-2412: the assistant runs under the live policy (E5)

- Status: Accepted (2026-12-07), eng/live-policy-e6-e5
- Code: `src/api/session.hpp` (`exemptFromLivePolicy`, `maySetShowApproved`, `CallOptions::showApproved`),
  `src/api/session.cpp` (`Session::livePolicyRefusal`).
- Tests: `tests/unit/test_api_attach.cpp` (the E5 case), `test_api_session.cpp`.

## Context

ADR-2320 split the assistant (`StudioAgent`) from the person's session (`Studio`) but kept both exempt from the live
policy, so the assistant's show hold lived in the control plane (ADR-2391). With the per-tool policy in the catalogue
(ADR-2411) the engine can hold the assistant too.

## Decision

- The live policy exempts the person's operator session only (`exemptFromLivePolicy`). `isStudioClient` is deleted, with
  no alias. The assistant gets BUSY (`details.liveShow`, `retryAfterMs`) for every Paused and Never tool while a show
  runs, as an external client does. Reads and Safe tools run.
- `CallOptions::showApproved` is an operator's approval of one call during a show. It is honoured only for
  `ClientKind::Studio` (`maySetShowApproved`). The assistant's session and every external session ignore it, and it is
  not a wire field, so a JSON-RPC or MCP client cannot send it. The person's session is exempt today because Studio gates
  its own controls; the flag is the engine half of an approval that stays valid when F-12 removes those interim rules.
- The control plane's show hold (ADR-2391) is unchanged here; F-12 removes it. Both now refuse, the hold first.

## Consequences

During a show the assistant can no longer edit parameters, the camera or the environment, or run jobs and imports. That
is owner decision 3 (2026-12-07). Its refusal reaches the model as an ordinary BUSY.
