# ADR-3253: A walk begins with its feet on the ground

Status: accepted. Extends ADR-3230 (a seek replays what the clips were asked).

## Context

A walk clip opens in the middle of a stride: one foot is planted and the other is already in the air. A character that stands
has both feet on the ground. Fading from one to the other slides both along with the body: on the walk measured, the planted
foot by 7 to 28 cm and the stepping one by 43 to 71.

A foot lock does not mend it. The stepping foot has to get from where it stands to where the clip puts it down, and holding
the planted one while the body leaves at speed wants a leg up to 13 percent longer than the character has.

A scripted walk made it worse: it was at full speed in its first frame.

## Decision

- **The first step is made, not faded.** When a walk or a run begins from a clip that is neither, where both feet stand is
  remembered in the world. The planted foot stays there until shortly before the clip lifts it, never before the other is down,
  and goes the clip's way from then on, losing what it was off by as it goes. The other is lifted from where it stood and put
  down where, and when, the clip puts it down. From then on the pose is the clip's.
- **A leg does not straighten to do it.** Near its full length the heel comes up over the ball of the foot, as a foot left
  behind does, and the leg never gets past the greater of 98.8 percent of its length and what it stood at. Once the foot is off the ground the
  leg comes out of that stretch over 13 percent of its length, or the knee gives in one frame.
- **It is a setting of the character, `gait.firstStep`, off unless a scene says so.** Off, the pose is the clip's to the bit. A
  character that a patch adds, with a walk among its clips, has it on unless the patch says otherwise.
- **A scripted walk of such a character gains its speed at `gait.accel`.** It goes a little faster than written after that, so
  it is where it was written to be at the end of every segment, as long as its clip can be played fast enough for the feet to
  match the ground. Turns go with the distance, so the path is the same path. Where the clip cannot keep up, the walk arrives
  later, a stand after it is shortened by as much, and the tool's answer gives the new time.
- **What is remembered is taken on two steps**: the one the walk begins on and the one that lifts the planted foot. A seek's replay
  works those out and no others, and the checkpoints carry them.

## Consequences

- When a foot comes down is the clip's to say, before and after: footfalls, glows and sounds of a character that finds its own
  way do not move. Those of a scripted one do, because its body gains speed.
- It is two legs of a hip, a knee and a foot. A character without them is posed as before, and so is one whose pose comes from a
  motion provider and one whose clips carry its body.

- Measured at 60 frames a second on two bodies, the alien and a human skeleton with longer legs, from standing, while pivoting and while
  turning, at the clip's speed and at 0.6 of it. Feet near the ground slid 15 to 25 cm instead of 43 to 103 on the human, and 96 to
  178 instead of 174 to 298 on the alien, whose clip slides in every step. The knee bends at most 7.5 degrees a frame instead of
  6.4 on the human and 14.9 instead of 14.1 on the alien. Some of that is the scripted walk going faster to be on time: the steady walk after it has 6.8
  and 14.9. The human is not in the repository, so its part was measured by hand and no test repeats it.

## Limits

- **Stopping is still the clip's.** A closing step would need to know where the body will stand before it gets there: the walk
  that is ending says when its last foot comes down, the script or the path says where, and the standing pose says how the feet
  lie. A body that finds its own way decides to stop without saying so ahead, so its speed would have to be planned a step
  early. That is a change to the behaviours, not only to the pose.
- A walk that turns into a run within its first step fades between the two, and a foot may slide in that fade.
- A crowd's walkers are drawn from shared poses and refuse the setting.
- A walk first shown more than a tenth of a second after it began, on a character posed that seldom, has no first step.
