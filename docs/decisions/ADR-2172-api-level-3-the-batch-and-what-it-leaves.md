# ADR-2172: API level 3 -- one batch, two phases, and the S8 gaps it fixes and leaves

- Status: Accepted (2026-11-26) for phase A, eng/engine-api-api3. Phase B (jobs and renders) is pending stage S10.
- Code: ADR-2170, 2171, 2173, 2174 and 2175
- Docs: `docs/api/migration-2-to-3.md` (the client's list), `docs/api/README.md` (default routes, units, route maths)

## Context

The UI-readiness audit (113-engine-architecture/05-ui-readiness, UI-READINESS-REPORT.md) and the S8 PoC both found
contract changes that alter existing results. The decision recorded there: one API level 3 bump after S8, so the
PoC ran on a stable level 2, with every breaking change batched. Stage S10 (Studio adopts EngineHost) owns the job,
render and host files, so the batch is split: phase A (documents, projects, assets, transactions) here; phase B
(job ids, render provenance, the output manifest, the `job.wait` lock wait) after S10 merges. `kApiLevel` rises
once, at the end of phase B, with `tools/gen_api.sh --baseline`.

## Decision

1. Phase A writes the breaking changes and does not raise the level. Until phase B the T5 breaking-change test fails
   on exactly these breaks, which is the expected state of this branch:
   `modulation.create` no longer accepts `attackMs`, `decayMs`, `envelope`, `envelopeFallPerSecond` (now `chain`,
   ADR-2175); `transaction.begin/commit/rollback/status` no longer return `changedTargets` (now `affected`,
   ADR-2174). The behavioural breaks the detector cannot see are listed in the migration notes: `ifDirty` and
   `ifExists` refusals, `save_as` writing a scene and copying files, `asset.import` refusing a different file of the
   same name, `asset.get`'s `UNSUPPORTED`, `project.save` writing a scene.
2. The `since` of every tool whose contract changed (`project.open`, `create`, `save`, `save_as`, `close`,
   `asset.import`, `asset.get`, `modulation.create`, `modulation.list`, `transaction.*`) moves to 3 with the bump;
   `since` may not exceed the current level, so phase A leaves it.
3. The S8 gaps (S8-REPORT.md section 5), decided:

   | # | Gap | Here |
   |---|---|---|
   | 1 | one GLB is one node | not an API defect: documented by the gltf-export contract; per-part addressing is a feature for later |
   | 2, 3 | scene edits lost by a save; `save_as` not self-contained | fixed, ADR-2170 and 2171 |
   | 4 | a re-import silently overwrites | fixed, ADR-2173 |
   | 5 | no delay, threshold or offset on routes; `amount` capped at ±8 | fixed, ADR-2175: the engine's chain already had all three; the API now takes it. The ±8 cap stays (it is the hazard range the route audit reasons about) and is documented with `chain.gain` as the way past it |
   | 6 | `render.probe` is a bounding sphere | phase B: `render_tools.cpp` is S10's. A projected-bounds rectangle is the fix |
   | 7, 8 | default routes, units, op maths undocumented | documented in `docs/api/README.md`: the six defaults with what each moves, units (metres, Euler degrees and the ±360 range, lux/candela/nits, cone degrees, what `emissiveBoost` multiplies), the op order (replace, multiply, add, min, max; creation order within one) and the chain's stages |
   | 9 | `job.wait` returned while the job still waited for the GPU lock | phase B (jobs) |
   | 10 | stale `camera.get` on a host that runs no frames; tools without an output schema | `project.save` and `save_as` gain output schemas, `project.close` has one; the rest is S10's and the ratchet's |
   | 11 | `asset.get` NOT_FOUND on a copied project | fixed, ADR-2173 |
   | 12 | no calibration from a boost to screen brightness | rejected for the API: it depends on exposure, bloom and the tonemap, and a render measures it exactly; documenting what `emissiveBoost` multiplies is what the API can say |

## Rationale

One bump is one migration for every client. Writing the breaks before the bump keeps phase A reviewable while S10
runs; the failing T5 is the reminder that the bump is owed, and it names exactly what breaks.

## Revisit triggers

- Phase B lands: add its breaks to the migration notes, set `since`, raise `kApiLevel` and rewrite the baseline in
  one commit.
