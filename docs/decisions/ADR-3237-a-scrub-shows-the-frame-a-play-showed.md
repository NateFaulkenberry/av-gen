# ADR-3237: A scrub shows what the director wrote when a play shows it

Status: accepted

## Context

A frame rebuilds its finals from the bases and then runs the director, which writes bases. So a play shows a hide, a show
or a step of a ramp one frame after the director decided it. The frame a seek lands on skips the director, because the
replay already ran it at that instant (ADR-800), but its finals were built from the new bases. A scrub to that one frame
showed the change a frame early: in Glowmere Valley 3 the bull was gone at 71.883 s after a scrub and still there in a
play.

A rig that is hidden is not posed. In a play, the frame it was shown again took its "frame before" from the pose it had
when it was hidden, so a motion blur streaked it across that difference. A scrub to that frame did not.

## Decision

- The play is right, and no film changes on that account. The director keeps what each base it changed in its last update held before, in its checkpoints
  too, and the landing frame puts those finals back.
- A hidden rig forgets its frame before. Shown again, it starts without motion. This changes one frame of a play, the
  first after a skinned character is shown again, where motion blur is on.
- A hidden character touches nothing and presses nothing, which was already so, and is now tested.

- A foot layer reads the ground under the last pose, so a seek poses the last steps before its target again and the error
  shrinks a little at each. A scrub poses 32. A render poses 64.

## The tolerance

At 32 steps, four of the 180 whole seconds of Glowmere Valley 3 have a drawn character whose pose is not the play's to the
last bit: 52, 113, 174 and 178 s. Measured at 113 s, the difference is millionths, far under a pixel. At 64 steps none of
the 180 differ.

It is accepted for a scrub because 64 steps nearly double a short one: from about 49 to 85 ms of processor time in that
piece, and from about 360 to 655 ms with 100 motion-matched characters. A render seeks once, so it takes 64, and a test holds
a render started at each of those four seconds to the whole render's poses, bit for bit. Posing until nothing changes was
considered: a replay only runs forward, so by the time a pose is seen not to have settled it is too late to start sooner.

## Consequences

- A hidden character's last pose still differs between a play and a scrub. Nothing draws it or reads it for contacts.
