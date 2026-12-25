# ADR-3291: An arm goes from pose to pose the way an arm goes

Status: accepted

## Context

Two finished clips passed every check and were wrong to anybody who looked. In one, both palms turned from front to back and the two thumbs swung to the same side of the picture. In the other a hand
was raised for a clap, and the elbow and forearm flew round behind the back first.

Measured per frame, on both arms:

- **The turn.** A hand's key is a direction in the chest's space, and between two keys the hand took the shortest turn there. Palm front to palm back is exactly 180 degrees, so which way is
  shortest is chance. One forearm went from 69 degrees palm down to 110 palm up by way of 0. The other went by way of 180. From there to a point both arms took the short way, and it was the
  impossible one for both.
- **The elbow.** Its side was the direction of a pole, projected off the line from shoulder to wrist. When a hand rises from the hip to over the shoulder, that line passes through the pole, and the
  elbow's side is flung to the other side of the arm: 184 degrees in 0.4 s.
- **The way.** The hand itself went in a straight line, which passed 23 cm from its own shoulder, so the elbow folded to 127 degrees with the forearm behind the back.
- **The hanging arm.** The pole's usual place put the elbow of an arm that hangs out to the side. That is an arm already wrung round by 80 degrees, so everything it did next started near where an arm
  stops.

## Decision

In the character's rig, for the spans between two hand keys that ask for different things and where no clip has the arm:

- The forearm's turn is counted as an arm counts it: 0 with the thumb up and the elbow bent, above 0 with the palm turned up, below 0 turned down. The hand goes from pose to pose in the
  arm's own terms, one number for the turn and the wrist's bend, eased from key to key and never past a key. An arm ends near 90 degrees either way, so there is always one way to go. A
  mirrored pose gives a mirrored number, so mirrored motion follows.
- The elbow swings from the side it is on to the side it goes to, eased in the same way, about the line that carries it. Through a big swing it is led low and outside. Where both ways round are
  long, the one that keeps the elbow low is taken.
- A straight way that would fold the arm is turned into an arc about the shoulder, a little to the front.
- An arm that hangs has its elbow behind it, unless the performance gives it another side.
- A pose that asks a hand to lie further round than a forearm turns is helped by its elbow, by at most 70 degrees and only where the performance gave the elbow no side.
- A hand that is on nothing gives way by up to 1.5 % of the arm's length as the arm comes to full stretch. A breath moved the elbow of an almost straight arm by 15 degrees.

`performance.check` measures every frame of both arms in the file the engine plays, against the joints alone:

- **`arm_turn`**: a forearm turned past 115 degrees palm down or 130 palm up. The palm is read off the first joints of the fingers, which leans it some 20 degrees.
- **`wrist`**: a hand more than 95 degrees from its forearm.
- **`elbow`**: an elbow more than 15 degrees the wrong way. The line it bends about is taken from the clip's own bent frames.
- **`elbow_round`**: an elbow that goes more than 130 degrees round the line from shoulder to wrist in 0.4 s, on an arm that is bent, and more than 90 degrees for each arm's length the
  hand goes meanwhile. A fast stroke on a drum went round 163 degrees over 2.7 arm's lengths and looked right. The flung elbows went round over 1.1 to 1.8.
- **`arms_part`**: two arms that start in one mirrored pose and end in another, within 1.5 s, and are more than 45 degrees of turn apart between, with
  the two hands still at mirrored places. Arms that march or roll part because they are at different things.

## Consequences

Takes made before this can fail the new checks, and a performance built again moves its arms by another way than it did. A filmed clip is measured by the same limits, and its arms
are left as they were filmed. A strange shoulder is not measured: an upper arm may still go further back than a person's.
