# ADR-2172: API level 3 -- one batch, two phases, and the S8 gaps it fixes and leaves

- Status: Accepted (2026-11-26), eng/engine-api-api3: phase A, then phase B after S10 merged; the level is 3.
- Code: ADR-2170, 2171, 2173, 2174, 2175 (phase A); ADR-2176, 2177, 2178, 2179 (phase B); `api/version.hpp`
  (`kApiLevel` 3), `schemas/tool-catalogue-baseline.json
- Docs: `docs/api/migration-2-to-3.md` (the client's list), `docs/api/README.md` (default routes, units, route maths)

## Context

The UI-readiness audit (113-engine-architecture/05-ui-readiness, UI-READINESS-REPORT.md) and the S8 PoC both found
contract changes that alter existing results. The decision recorded there: one API level 3 bump after S8, so the
PoC ran on a stable level 2, with every breaking change batched. Stage S10 (Studio adopts EngineHost) owns the job,
render and host files, so the batch is split: phase A (documents, projects, assets, transactions) here; phase B
(job ids, render provenance, the output manifest, the `job.wait` lock wait) after S10 merges. `kApiLevel` rises
once, at the end of phase B, with `tools/gen_api.sh --baseline`.

## Decision

1. Phase A wrote the breaking changes without raising the level; until the bump the T5 breaking-change test failed
   on exactly these breaks:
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
   | 6 | `render.probe` is a bounding sphere | fixed in phase B, ADR-2179: the rectangle of the node's projected vertices |
   | 7, 8 | default routes, units, op maths undocumented | documented in `docs/api/README.md`: the six defaults with what each moves, units (metres, Euler degrees and the ±360 range, lux/candela/nits, cone degrees, what `emissiveBoost` multiplies), the op order (replace, multiply, add, min, max; creation order within one) and the chain's stages |
   | 9 | `job.wait` returned while the job still waited for the GPU lock | fixed in phase B, ADR-2178 |
   | 10 | stale `camera.get` on a host that runs no frames; tools without an output schema | fixed in phase B, ADR-2179: `Engine::settle`, and 37 more output schemas (69 listed without one before phase B, 34 after) |
   | 11 | `asset.get` NOT_FOUND on a copied project | fixed, ADR-2173 |
   | 12 | no calibration from a boost to screen brightness | rejected for the API: it depends on exposure, bloom and the tonemap, and a render measures it exactly; documenting what `emissiveBoost` multiplies is what the API can say |

4. **Phase B** (after S10): job ids unique beyond the process and the client named as it introduced itself
   (ADR-2176); render provenance, the `avgen-render` manifest, `output.list` and `affected.jobs` (ADR-2177);
   `job.wait` and the GPU lock wait (ADR-2178); the clean-room S8's stale and silent reads, the probe, the output
   schemas and the packaged docs' headers (ADR-2179). Its breaks: job ids `<session uid>/job-N`; the record's,
   result's and submit's top-level `snapshot` removed (it is `provenance.snapshot.path`); a lock-waiting job's
   phase text. Then, in one commit, every tool whose contract changed in either phase gets `since: 3`, `kApiLevel`
   becomes 3 and the baseline is rewritten (`tools/gen_api.sh --baseline`).

## Deferred to the 115 engine programme

| Item | Why deferred |
|---|---|
| Emissive textures that render (clean-room finding 1) | owner decision: its own renderer and importer branch, `eng/emissive-texture`, which owns gltf-export.md and the audit's emissive rule |
| Never-saved sessions reported dirty (02-project-lifecycle G4) | owner decision: ADR-440 stays |
| Lifecycle calls refused inside a transaction even when accepted (G6); an atomic save through a temporary file (G7); relinks and the document's identity (G8); `engine.requires` (G5) | each is its own contract; none was asked for by a client in S8 or the clean room |
| `revision` in every envelope; a record of closed transactions for `transaction.status` (P2-c) | additive; no level bump needed |
| Structured job warnings (P2-d); the GPU adapter in provenance | additive; the adapter needs the device, which a CPU host never has |
| `asset.inspect` and the cheap header tier of `asset.get` (03-asset-inspection G3, G4); a `.gltf` import into its own folder (G1) | additive or behind its own decision (the id's shape) |
| The remaining 34 tools without an output schema | the Director's and the performance tools' outputs are large and still moving |
| Signal semantics (which signals are auto-gained, smoothed, held) and render controls through tools (codec, quality, supersample, mux), clean-room gaps 4 and 8 | documentation and additive inputs, UI-facing: agent 1 of the programme |

## Rationale

One bump is one migration for every client. Writing the breaks before the bump keeps phase A reviewable while S10
runs; the failing T5 is the reminder that the bump is owed, and it names exactly what breaks.

## Revisit triggers

- The next breaking change: level 4, one batch again, with its own migration page.
