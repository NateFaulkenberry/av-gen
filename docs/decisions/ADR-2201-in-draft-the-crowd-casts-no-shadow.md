# ADR-2201: in Draft the crowd casts no shadow, and a treatment never changes simulation

- Status: Accepted (2026-11-26), eng/115-draft-renderer (115 Stage B item 2; Draft addendum §5.2 "Crowd")
- Builds on ADR-2200 (the Draft view) and ADR-1095 (the shadow-caster floor, the same site).
- Code: `src/rendering/skinning.hpp` (`SkinningRenderer::draftDeclaration`: default Reduced, Full|Reduced);
  `src/rendering/scene_renderer.cpp` (the caster selection: a non-hero skinned entity is not offered to the shadow
  views when the crowd is Reduced).
- Tests: `tests/rendering/test_draft_view_gpu.cpp` (`[adr2201]`).

## Context

Neon Dreams' crowd is 754 rigs, about 4,400 skinned draws, most of the shadow draws. The Draft addendum's crowd
treatment starts with the cheapest part that needs no new asset: the crowd stops casting.

## Decision

1. The crowd's Reduced treatment is the renderer half only: **a skinned entity whose importance is not Hero is not
   offered to the shadow views** (`importanceLeverWeight` 0 is the exemption every live lever uses). It still draws,
   is still posed and still receives shadow.
2. Posing rate, LOD and proxies are the crowd owner's (Agent 3) and are not here. **Nothing in a Draft treatment
   reads or writes simulation state**: rigs are posed exactly as in Full, so switching back shows the same world.
3. In Full the selection is unchanged (the test is guarded by the treatment, which is Full in Full).

## Consequences

- The badge reads "Crowd: reduced -- the crowd casts no shadow".
- Measured on Neon Dreams by the 115 Draft measurement: the shadow pass costs ~21 ms at Emergency; how much of it is
  the crowd is reported in the branch's merge note.
