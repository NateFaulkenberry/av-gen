# ADR-2405: the actor on engine calls (C2 Piece 1)

- Status: Accepted (2026-12-07), eng/c2-actor
- Code: `src/api/session.{hpp,cpp}` (`Actor`, `CallOptions::actor`, `Session::effectiveActor`, the call log, `attribution`),
  `src/ai/tool_context.hpp` (`ctx.actor()`), `src/api/render_tools.cpp` (`provenance.actor`), `src/ai/engine_tools.cpp`
  (`importedBy`; `changes` for eight tools), `src/ai/tool_runner.cpp` (sets the actor from the attach role)
- Tests: `tests/unit/test_api_actor.cpp`; docs: `docs/api/transactions.md`. Additive: `kApiLevel` is unchanged.

## Context

Plan C2 (multi-agent) needs Studio to say which agent made which change. The engine knew only the client kind.

## Decision

1. `CallOptions::actor {role, delegation}` is honoured only when the session's client kind is Studio or StudioAgent. That
   kind is fixed by the host when it makes the session and `initialize` cannot change it (it sets name and version only),
   and the field is not a wire argument, so no MCP or JSON-RPC client can pass as Studio's agent. Any other session names
   the actor `<kind>:<name>`. Without an actor a Studio session is `person`; a StudioAgent one is `assistant`.
2. The open transaction keeps `callLog`; it rides the shared `runOnHost` path, so any tool (E1's `document.patch
   {document:"project"}` included) gets it with no change.
3. Commit and rollback add `affected.attribution`, a join of `affected` on the targets calls named. No per-call diff.
4. `provenance.actor` is fixed at submit; `importedBy` is stored in the asset manifest entry's kept-verbatim extras.
5. Coverage sweep: `scene.create_node`, `scene.delete_node`, `scene.set_parent`, `sequence.add_marker`, `add_shot`,
   `add_overlay`, `field.create` and `world.generate` recorded no `changes`, so everything they did was unattributed.
   They now name `nodes/<name>`, `sequence/...`, `fields/<name>` or `*`. The sweep test fails if a tool in its table
   leaves a parameter or node unattributed.

## Consequences

Implicit (per-call) transactions have no log: their one call is the whole story. `affected` has no per-item list for
the sequence domain, so those notes name the call but no `attribution` entry exists for them.
