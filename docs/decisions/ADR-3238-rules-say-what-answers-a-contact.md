# ADR-3238: Rules say what answers a contact

Status: accepted

## Context

The contact log says what touched what (ADR-3231), and one thing answered it: plants (ADR-3235). A second answer written
the same way would have been a second system that knows about feet.

## Decision

- **A scene has a `contacts` block**: surfaces it names for itself, rules (`when` a contact is like this, `do` these),
  overrides of a rule for a shot, and how many answers may show at once. A scene without one behaves as before.
- **One table holds the kinds of answer**: glow, burst, ripple, signal and pulse. The file format, the schema, the tools,
  the refusals and the overrides are all made from it. A new kind is a row, and a place that draws it. Nothing that
  notices contacts knows of any of them.
- **An answer is a function of the log, the rules and the second.** Nothing is kept from frame to frame. A glow's
  brightness, where a speck is and how far a ring has got all follow from when and where it was touched, so a play, a
  scrub and a render show the same.
- **Characters and crowds have separate shares** of each kind. When more are asked for than fit, the newest show, and one
  about to lose its place fades first. Which show does not depend on the frame rate or the machine. The log is the same
  whatever the shares are.
- **Everything held back has a reason**, which `contact.responses` gives: its place was taken, the touch was too light, the
  rule is off there, or the parameter does not exist.
- **Glows are drawn into one map from above** that every lit surface reads: 1024 texels over 40 m round the camera, and
  again over 160 m. It keeps the brightest and the height it lies at, so a glow on a floor is not on the ceiling below. Its edge and
  its brightness wander with the ground, by noise that belongs to the place.
- **Specks are not simulated.** Each one's path is written out from its burst's seed and age.
- **Rings are part of the water's own surface**, and it reflects by them.
- **Signals and pulses reach the frame after**, as an entity's do. A signal is an ordinary event: routes and effect
  triggers use it, and a seek replays the routes on it. A pulse is added after the routes.
- **An edit of the rules is one step on the undo history**, or part of the step of the request it was made in. Every edit is
  measured the same way, by comparing the rules before and after, so a new tool needs nothing of its own.

## Consequences

- A pulse cannot move, turn or resize things or change how characters behave: what they touch follows from that.
- A character's own reaction to a contact signal is not replayed in a seek, as for a set piece's beats.
- Light from a glow does not fall on what stands near it, but for a character in it: that takes a little from below, up to
  about the knee.
- The path tracer does not draw glows, specks or rings.
