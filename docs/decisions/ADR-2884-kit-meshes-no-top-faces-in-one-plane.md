# ADR-2884: no Neon Dreams kit mesh has two parts with a top face in one plane over the same ground

Status: accepted (2026-12-17), eng/engine-followups-1217

Follows ADR-2830, which fixed `pier_span_22m` and listed the other kit meshes its scan flagged.

## Context

ADR-2830's scan counted pairs of up faces whose bounding boxes overlap, so it flagged every pair of neighbouring triangles on a
curved ring (the round decks, 960 and 2204 "overlaps") and every sliver. The footprints' real overlap area separates them:
the round decks, the shophouses, stacks, bench, pergola, pavilion and band stage have only seam slivers (0.001 to 0.008 m2).
Four meshes have overlaps of 0.3 to 13 m2 with two different materials, which is a depth fight:

| mesh | the two top faces | overlap |
| --- | --- | --- |
| `decks/deck_quay_6m` | the 8.6 m deck boards and the two 0.24 m edge trims, both topped at height 0 | 0.70 m2 |
| `garden/terrace_step_6m` | the 6 m deck and the 0.1 m downhill edge trim, both topped at 0 | 0.30 m2 |
| `stage/speaker_stack` | each cabinet's top and the metal lip over it (the lip's top was the cabinet's top) | 0.75 m2 |
| `buildings/mooring_gallery_slab` | the first block's top cap and the upper block's first gallery slab, both at 16.0 m | 13.0 m2 |

## Decision

Fixed at the generator, as ADR-2830 did the pier, and regenerated with `nd_kit.py --only buildings,decks,garden,stage` (the run
is deterministic: only these four GLBs differ from the committed ones):

- `deck_quay_6m`: the deck slab is 8.16 m wide, the edge trims (0.24 m) are flush against it (`nd_kit_mooring.py`).
- `terrace_step_6m`: the deck is 5.9 m deep, shifted 0.05 m, so the 0.1 m trim is flush against it (`nd_kit_garden.py`).
- `speaker_stack`: the lip's top is 1 cm under the cabinet's (`nd_kit_stage.py`).
- `mooring_gallery_slab`: a gallery slab on a lower block's roof (first floor of a block that does not start at the ground)
  stands 1 cm proud of the cap (`nd_kit_mooring.py`, `galleries`).

`tests/unit/test_nd_deck_kit.cpp` now scans every committed GLB under `examples/neon-dreams/meshes` and fails on any
pair of different parts with an up face in one plane whose footprints overlap by more than 0.05 m2 (a polygon clip, not boxes).

## Consequences

The four meshes no longer fight for their top faces. Seam slivers under 0.05 m2 are accepted (a ring's neighbouring rows share
an edge, not an area). The owner's project copy needs these four files.
