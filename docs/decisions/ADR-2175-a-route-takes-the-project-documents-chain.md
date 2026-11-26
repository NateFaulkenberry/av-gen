# ADR-2175: a route made through the API takes the project document's processor chain

- Status: Accepted (2026-11-26), eng/engine-api-api3 (Engine API level 3 batch, phase A; S8 gap 5)
- Code: `ai/engine_tools.cpp` (`modulation.create`'s `chain`, built from `params::chainFileKeys` and read with
  `params::chainFromJson`; `modulation.list` reports `chain`)
- Docs: `docs/api/README.md` ("Stems, signals and modulation")
- Tests: `tests/unit/test_api_level3.cpp` (`[adr2175]`), `tests/unit/test_ai_tools.cpp`,
  `tests/integration/test_ai_control_plane.cpp`

## Context

S8 built every threshold from three to five routes (an add of the signal, an add of a negative constant through a
signal that is always 1, a max with the rest level), approximated a travelling delay with growing attack times, and
split gains above 8 across routes. The engine's `ProcessorChain` already has every stage that would have done it in
one route -- `delayMs` (ADR-900), `gain`, `offset`, `curve`, `clamp`, `threshold` (`gate`, `binary`, `subtract`),
smoothing, envelope, `remap` -- and a project file's route carries it under `"chain"`. The API exposed four of those
fields, flat, with its own names.

## Decision

`modulation.create` takes `chain`: the keys `params::chainFromJson` reads, typed from `params::chainFileKeys()` and
the enum name lists, so the tool and the project document have one vocabulary and a new chain stage reaches the API
the day it reaches the file. The flat `attackMs`, `decayMs`, `envelope` and `envelopeFallPerSecond` inputs are
removed (ADR-441: no second spelling). `modulation.list` and the create result report each route's whole chain
(`chainToJson`) in place of `smoothing`. `amount` keeps its ±8 range; a larger depth is `chain.gain`.

## Consequences

- A breaking input change (T5 until the bump; the migration notes give the one-line rewrite).
- One S8 threshold can be one route, `chain {threshold: "subtract", thresholdLevel: 0.55, gain: ...}`, and the
  shockwave's stages one signal each with a growing `chain.delayMs` instead of growing attack times.
