# ADR-3281: A performance that travels is a clip in place and keys on its actor

Status: accepted

## Context

A performance that walks has a body path. Left in the clip, the character's node stays behind while its mesh leaves:
the camera, the lights, contacts and culling all look at the wrong place, and the next clip snaps it back. Root motion
from a clip (ADR-337) integrates, and is for bodies that walk themselves.

## Decision

The movement is cut in two at publishing. The clip is in place: every joint relative to the body's planar position
and heading at that frame. The path is linear keys on the sequence actor that plays the clip (`seq::travelKeys`), placed at
the cue's second, turned and scaled to where the performance starts. Up and down stays in the clip.

Both halves are functions of the timeline second and nothing else, so play, scrub and render agree without any new state.
Keys the line between their neighbours reproduces to half a millimetre are left out, a turn counting for what it moves a
foot half a metre from the middle. A heading that passes a full turn is written so that no key turns the long way.

The cue's `adjust` is `"final"` (ADR-3280): a layer that holds a foot would correct feet the clip already holds.

## Consequences

The engine needs no change to play a travelling performance. Moving a performance is moving its keys. The two halves
belong together: a clip played without its keys walks on the spot.

## Tests

`tests/unit/test_performance_travel.cpp`, on a made-up walker: planted feet at 24, 30 and 60 frames a second, from the
origin and from another place, heading and scale, through a turn while walking, a turn on the spot and a step back;
play, seek and a part-way start equal.
