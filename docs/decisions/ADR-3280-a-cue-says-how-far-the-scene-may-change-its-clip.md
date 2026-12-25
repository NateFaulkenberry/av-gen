# ADR-3280: A cue says how far the scene may change its clip

Status: accepted

## Context

A character's node authors pose layers: feet to the ground, feet held through a step, stride, lean, sway, look. They
make one walk clip serve many places. A performance made for one body is the opposite: its feet are already planted, its
weight already shifted, and every layer on top is damage. The clip on screen was not the clip that was made.

## Decision

A clip cue on a sequence actor takes `adjust`:

- `"fit"`, or no field: every layer as authored. Nothing on this path is changed.
- `"height"`: feet on a ground-driven layer go up and down to the height of the ground, and the hips with them. Every other
  layer is off: feet held through a step, stride, lean, sway, look, reach, and the tilt and bob the body's behaviours add.
- `"final"`: every layer is off. The clip's joints are drawn as the file has them.

It was asked for as `feet`. `"final"` turns off far more than feet, so it is named for what it does.

- The share each layer keeps is a pure function of the timeline second (`seq::poseFitAt`), set before a pose on a played
  and on a replayed step alike. It is stored on the rig's layer stack, never in the scene file.
- A change of share is a smoothstep over the cue's own blend; the way back is over the body's own. A cue with a blend of 0 is
  a cut, and cuts this too.
- A performing body counts as airborne to its behaviours, so it has no ground plane. A `"height"` or `"final"` cue brings
  its own, from the terrain under the body, or the feet would have nothing to follow. `"fit"` stays without one.
- What fades out fades from where it was. The body's tilt to the ground and what its lean reads are held as they were when the
  performance took it: put on its mark at full speed, a body would otherwise lean into the jolt. When it is handed back, the
  ground follower goes on from the height the performance left it at. All of this only where a cue is not `"fit"`.
- A layer at a share of 0 still updates what it remembers, so a seek and a play enter the next step alike.
- Contacts are read off the clip and the body, not off the layers, so a performing body goes on reporting them.
- A load that meets an unknown value warns and uses `"fit"`. An edit through `document.patch` is refused.

## Consequences

A performance that travels carries its path on the actor (ADR-3281). Limits: `"height"` follows terrain, not the top of
a model; a rig posed at a lower rate at a distance is still posed at that rate.

## Tests

`tests/unit/test_clip_adjust.cpp`, on finished joints through the engine: `"fit"` against no field to the bit, played and
sought, on two scenes; `"final"` against the same body with no layers; `"height"` moves legs only; no jump on the way in or out;
play, seek and part-way starts equal to the bit at 60, 30 and 24 frames a second, with "fit" as with the others.

An earlier version of this page said a handed-back body differs by up to 30 mm between a play and a seek at 30 and 24. That
was the test's error: it did not tell the engine its frame rate (`setSeekFrameRate`, ADR-2239), as every render job does.
