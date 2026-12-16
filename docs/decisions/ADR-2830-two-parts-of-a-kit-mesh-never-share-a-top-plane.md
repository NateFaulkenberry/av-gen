# ADR-2830: two parts of a kit mesh never share a top plane over the same ground

Status: accepted (2026-12-15), eng/115-pier-flicker

## Context

The Neon Dreams film flickered on the right-hand edge of the pier deck as the camera passed it (box mean luma, frames
720-764: 3.58 / 2.17 / 1.48; all local lights off: 0.11). The cause was found by elimination, not by guessing: one light
(the Great Lantern) carried the whole flicker and only through its specular term; the flicker did not move with
FXAA, 4x supersampling, a 4x longer motion-blur shutter, a larger near plane, the normal map, the roughness texture or
the lobe width; a render with motion blur, grain and dither off still showed it; the per-pixel trace showed a strip along
the deck edge that switched between two brightness levels from frame to frame; removing the two `pier_span_22m` nodes
took the flicker from 4.32 / 2.31 / 1.54 to 0.68 / 0.45 / 0.41, removing any other deck piece changed nothing.

`pier_span_22m.glb` has a `deck` slab 5.5 m wide whose top is at height 0 and, on each long edge, a `trim` box 0.2 m wide
whose top is also at height 0 and lies over the outer 0.2 m of the slab's top. Two top faces in one plane over the same
ground: the depth test cannot order them, which one wins changes with the camera by a rounding error, and the two have
different materials (about 122 against 77 in the render). The strip is only visible when something lights the
specular lobe, which is why one bright light made it look like a light flicker.

## Decision

1. The deck slab of `pier_span_22m` is 5.1 m wide (the trims are flush against its sides), in `nd_kit_mooring.py`. The
   GLB is rebuilt with `nd_kit.py --only decks`; only that file changes.
2. `tests/unit/test_nd_deck_kit.cpp` reads the GLB and fails if two different parts have an upward flat triangle at the
   same height whose footprints overlap. It reports 32 overlaps on the old mesh and 0 on the new one.

## Not done (found by the same scan, left for the owner to judge)

`deck_quay_6m`, `deck_round_14m`, `deck_round_27m` and a number of building and garden meshes report the same pattern
(the scan counts overlapping boxes, so some may be false positives on curved parts). They did not show in this
window and were not changed.

## Consequences

The pier's deck edge no longer fights itself. Flicker with the film's setup: 3.58 / 2.17 / 1.48 to 2.72 / 0.92 / 0.58.
A mesh generator that puts a trim on a slab's edge must inset the slab or sink the trim; the test covers the pier only.
