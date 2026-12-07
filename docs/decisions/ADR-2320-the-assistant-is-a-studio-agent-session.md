# ADR-2320: The assistant is a `StudioAgent` session, distinct from the person's `Studio` session

- Status: Accepted (2026-11-29), eng/claude-attach (U-18; plan `114-studio-ui-overhaul/05-claude-accounts/PLAN.md` §2.3)
- Code: `api/session.*` (`ClientKind::StudioAgent`, `exemptFromLivePolicy` (ADR-2412; was `isStudioClient`), `mayReceiveGrants`, `maySetPerformanceMode`,
  `kPerformanceModeSetter`), `ai/control_plane.*` (`studioSessionOptions`), `app/application.*` (`initControlPlane`)
- Tests: `tests/unit/test_api_attach.cpp` `[adr2320]`

## Context

Studio runs two sessions on one host: the person's operator session (ADR-2268) and the assistant's (ADR-2153). Both
were `ClientKind::Studio`, so nothing in the engine could tell the person from the agent. E5 (the show hold moving
into the engine), E39 (no live control for the agent) and E48 (the agent never sets performance mode) all need that
distinction, and the attach endpoint (ADR-2321) makes the assistant reachable from a separate process, Claude Code,
which makes the distinction more urgent.

## Alternatives considered

1. A flag on `SessionPermissions` ("isAgent").
2. A new `ClientKind`.
3. Keep one kind and tell the sessions apart by client name.

## Decision

1. `ClientKind::StudioAgent` (wire name `studio-agent`) is the assistant's kind. `ai::studioSessionOptions()` uses it,
   so the session `Application::initControlPlane` creates (and every `ControlPlane`) is a `StudioAgent` session. The
   person's operator session stays `ClientKind::Studio`.
2. **Live control (E39).** `Session::create` clears `liveControl` for a `StudioAgent` session whatever it was asked
   for, and `narrow` can never add it back. `initControlPlane` no longer copies the editor's live-control decision
   into the assistant's permissions; it stays recorded in the operator session's.
3. **Performance mode (E48).** `maySetPerformanceMode(kind)` is true for `Studio` only. No tool sets performance mode
   yet (ADR-2176 proposes `session.set_performance_mode`); the session refuses a call to that name with
   `PERMISSION_DENIED` for every other kind, so the rule holds the day the tool is registered. `availability`
   reports it as not permitted.
4. **Grants (U-2).** `mayReceiveGrants(kind)` is true for `Studio` only. There is no grant code on main yet; this
   predicate is the one it must consult, and it refuses the agent exactly as it refuses external sessions.
5. **The live policy, until E5.** `isStudioClient(kind)` (Studio or StudioAgent) is what the live policy exempts. The
   assistant keeps the exemption it had as `Studio`: its show hold (O8) stays in the control plane, exactly where it
   is today. This is a recorded decision, not an oversight: E5 is the change that removes `StudioAgent` from the
   exemption, when the hold moves into the engine.

## Rationale

A kind is fixed at `create` and already drives the live policy, so it is the one place every rule can read without
trusting the client. A permission flag could be narrowed or widened by mistake and would mix "what may it do" with
"who is it". A client name is set by `initialize` (ADR-2161), so a client could choose it.

## Consequences

- `session.info.client.kind` says `studio-agent` for the assistant.
- Behaviour is unchanged for the assistant except that `liveControl` is false, which no tool reads today.

## Rejected alternatives

- A permission flag: it is narrowable state, not identity.
- Matching the client name: the client names itself.

## Revisit triggers

- E5 landed (ADR-2412): `StudioAgent` is no longer exempt from the live policy; `isStudioClient` is replaced by `exemptFromLivePolicy`.
- The performance-mode tool or U-2's grants land: they must call `maySetPerformanceMode` / `mayReceiveGrants`.
