# ADR-2429: A modulation route is edited in place, and a create that does not bind leaves nothing behind

- Status: Accepted (2026-12-08), eng/113-edit-gaps
- Used by: Studio's **E-6 Modulation** tab (`ui/114-e6`): the chain editor calls `modulation.set_route`; its "add route" row
  relies on the atomic create.
- Code: `src/ai/engine_tools.cpp` (`modulation.set_route`, `modulation.create`).
- Tests: `tests/unit/test_api_edit_gaps.cpp` (`[adr2429]`), `tests/unit/test_api_live_policy.cpp`.

## Context

A route's processor chain (ADR-2175) could be written only when the route was created. `document.patch {document: project}`
refuses the `routes` block ("refused with the tool that owns it", ADR-2397) and `modulation.set_depth` takes depth and
on/off only, so a person editing a route's chain had to remove the route and create another: a new index, the old route's
state and its place in the "creation order within one op" lost. Separately, `modulation.create` added the route, rebound,
and only then found that it had not resolved: it answered `CONFLICT` with the route still in the modulator, so a failed
call left a connection that does nothing (the failure this codebase keeps shipping, ADR-902).

## Decision

1. **`modulation.set_route {index, source?, target?, op?, polarity?, component?, chain?}`** changes one existing route in
   place. Only the fields passed change; depth and on/off stay `modulation.set_depth`'s (one owner each, no overlap).
   `chain` is **replaced whole**, in the project file's route-chain keys, read by `params::chainFromJson` (a key it does not
   know, or a value of the wrong type, is `INVALID_ARGUMENTS`); `{}` is the default chain. The edited route starts its
   chain's memory afresh (`state`, `lastOutput`), so a smoother fed by the old chain does not answer for the new one.
2. **Bound before it is kept.** The tool checks the signal, the target (exists, modulatable), the component against the
   target's component count and the chain, then installs the edited route and rebinds. If the bind says no (the crowd
   simulation refusal of an integrating chain, ADR-2225, is the case only the bind can see), the previous route is put back
   and the rebind repeated, and the call is `CONFLICT` with the route as it was. A route owned by a procedural graph, an
   entity's reactions or a world macro is `CONFLICT` (as `modulation.remove`): it would be recreated.
3. **One history entry.** `rebind` class, `undoable`, `mutatesProject`: the implicit transaction snapshots the routes
   before the call, so a call is one entry of the edit history, and a rollback restores the chain. The result is the route as
   `modulation.list` reports it, with its liveness verdict; a route the edit left dead or hazardous says so in the call's
   warnings (`route.dead`, `route.hazard`), as a create does.
4. **Live tier: Paused**, with `modulation.create`, `modulation.set_depth` and `modulation.remove`: it changes the picture and
   costs the whole-document snapshot until E40 (ADR-2411); a held-in-a-show decision is the same for every route edit, so a
   route can be neither created nor edited while a depth cannot be. (`never` would make the chain editor stricter than
   removing the route it replaces.)
5. **`modulation.create` is atomic.** A component the target does not have is `OUT_OF_RANGE`, before anything is added. A
   route that does not bind after it is added is **taken out again** (and the modulator rebound) before the call answers
   `CONFLICT`, so a refused create leaves the modulator as it was whatever host called it (the Session's own rollback
   already did for a Session; a bare registry did not). The liveness warnings are raised only for a route that is kept.

## Consequences

- API contract: one tool added (`modulation.set_route`, since 1); `modulation.create` gains `OUT_OF_RANGE`. The catalogue,
  `docs/api/tools.md`, `docs/api/mcp.md`, `schemas/tool-catalogue.json` and Studio's `tool_ids.gen.hpp` are regenerated
  (`tools/gen_api.sh`). The live-policy sweep names the new tool.
- `docs/api/transactions.md`: the modulation row says what a rollback restores.
- Not done: changing a route's `depthSource` / `depthMin` / `depthMax` / `depthDefault` / `optional` (ADR-900, ADR-1570).
  They are not a chain and no tab edits them; a later `set_route` field can take them.
