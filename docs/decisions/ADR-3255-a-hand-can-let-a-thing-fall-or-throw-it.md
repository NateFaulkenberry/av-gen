# ADR-3255: A hand can let a thing fall, or throw it

Date: 2026-12-27. Follows ADR-3254 (carrying), ADR-3238 (what answers a contact), ADR-3251 (edits).

## What it is

A planned contact with `"carry": true` may say what becomes of the thing at `to`: nothing (it stays where the hand leaves it, as before), `"release": "fall"`, or
`"release": {"to": [x, y, z], "height": 0.8, "bounce": 0.25, "spin": 1}`. `performance.actor` takes the same, with the second of the take. A scene without `release` is
worked out as it was.

## How

- When the contacts are set up, the whole way of the thing is worked out once, from the release to rest, and kept as a list of pieces. Where it is at a second is a
  formula on one piece. A play, a jump, a loop and a render have it in the same place, and nothing is written to a parameter.
- `contact/flight.hpp` is all that the rest knows of it: an outline, a release, what is around, and a `Flight` that answers for a second. Another way to work it out, a library's
  too, goes in there without a change to `release` or to a saved scene.
- One thing against what stays where it is. Things do not meet each other, nothing is stacked or jointed, nothing runs along with a piece. This is not a physics engine and
  is not to grow into one: what needs that waits for a library.
- The thing is up to a few hundred points of its own outline, which strike the solid models (`SolidMeshes::along`) and the ground's heights. 480 steps a second; the first time it
  meets anything the moment is found within a step.
- It leaves with the speed and the turn its place had over the last thirtieth of a second. A throw's speed is worked out from the place and the height, and corrected until the lowest
  point of the turning thing comes down there. Where there is nothing to come down on, its middle passes the place, for another hand to take it.
- On a slope it goes as it likes for a second after it first meets the ground; then the slope lets go of it over a second and a half, and it settles as on a floor. Without this a ball
  was still rolling after 12 seconds. The answer says that it was brought to rest.
- A slender thing that comes down on its end is given a very small turn, because nobody lets go that true.
- The same from every build: fixed steps, one thread, no library sine or exponential (a compiler works some out by itself, with another last digit; this was measured). The pieces are
  identical with and without optimisation, given the same answers from the ground.
- It is worked out again when anything it hangs on changes: the ground, a wall, the clip, the walk, the thing's size, the release. A way is kept while its shape,
  its release and what stands where it asked are the same, so a post moved elsewhere in the scene costs it nothing. During a show nothing is worked out (ADR-3251), and an edit is looked at when the show is over.

## Its landings

A bounce is often over between two frames: a box that fell 90 cm was seen by the landing detector only at its third touch. The way knows each of them, so what lands is taken from it: the
second, the place, the speed towards the surface, and when it is off again. Less than a tenth of a second in the air is no new landing. Going into water is one. Walls are not landed on.

## What it comes down on

Terrain, and models that stay. Over ground of tiles that rise and sink nothing is let go, and the answer says why. Water slows it and it sinks to the bottom; the answer says so. What moves or floats is refused as a place to come down on, and
otherwise it goes through it, which is said. Plants are not in its way.

## Left out

Things that knock others over, break, roll on, or float; characters who get out of the way.

## Cost

It is worked out when the contacts are set up: when a scene is loaded, and a few frames after an edit has come to rest. Both are on the frame thread, and never happen during a show.
Three stones over the ground of a large valley scene (100 nodes, a real terrain with water): about 13 ms more in the first frame when dropped and about 23 ms more when thrown, which
is aimed first, on top of the 223 ms which that frame takes without them (least of six runs each, on a machine that was not quiet). Afterwards a place is looked up in a list. An edit that
does not touch its way costs the reading of the thing's shape and a comparison.

## Checked

- `tests/unit/test_contact_flight.cpp` (the way by itself) and `test_throwing.cpp` (in a scene). Each part was switched off once and its tests failed: the way itself, the edit, the reuse,
  the speed at the release, the landings.
- The way's own tests give the same pieces when built with no optimisation and with each level of it, and from six threads at once.
- Three films (a stone dropped, a crate thrown, an orb tossed from one hand to another): at three seconds of each, a play and a jump have the same contacts and everything in the same place.
- 39 films of scenes without `release`, every body and light of every frame: none is changed by this. The three carrying films are the same pixel for pixel.
- Not tried in a live window, or during a real show.
