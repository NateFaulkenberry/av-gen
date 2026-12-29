# ADR-3260: Ground that floats is met where it is

Date: 2026-12-27. Mends a limit of ADR-3254.

## What was wrong

A node with a `bob` rides a cloud formation (ADR-2112): it is moved by an offset that follows from the second. Contacts took ground like that to be
where it was in the second they were set up, for good. A jump gave everything that floats the offset of the second it started from, and a
keyed thing that floats none. So contacts were wrong in a play, and different after a jump.

## What is done

- **Set up at rest.** Contacts are set up with every offset at zero, the same whatever second it is. A piece of ground and a kind of plant
  carry the number of their drift, and how far it can reach. At each step the recorder is told where each drift is, and what asks about the
  ground or a plant asks from there (`contact::Floating`, `Recorder::floatTo`). Nothing is built again as things float.
- **Each replayed second has its own offset.** A jump works out what floats for the second it is replaying. A keyed node that floats has
  its key and its offset, as in a play. Trails and follow cameras that read the replay get the same.
- **Within a step** a foot or a thing meets the ground where that was at that moment, and the speed of a landing is the speed between the two.
- **What a contact leaves goes with the ground.** Marks are kept where they are while the ground rests, and drawn where it is. So are glows,
  specks and rings.
- A key on a formation's `lift` counts, and an edited one makes the replay start again.

## Known

- What a route adds to a formation's `lift` is in a play and not in a jump, which has no routes. Contacts on such ground can differ after one.
- Terrain does not float, as far as contacts know, nor does what is scattered on it.
- What travels with a journey or drifts on water (`floats`) is not met as ground. As before.
- Carrying and letting go still say no where the thing, the character or the place to land floats (ADR-3254, ADR-3255).
- The tools work out how far a plant leant from where it was at the end of the look, so sideways drift makes that less exact.
- A crowd's walkers do not ride on what floats.
