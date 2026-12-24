# ADR-3289: A movement is measured for jumps, shakes and arms in the body

Status: accepted

## Context

A viewer turned down finished performances made from filmed takes: they shook, a leg jumped, hands went through the body. `performance.check` (ADR-3282) had passed them. It
looked at how fast a joint turns and how far a foot drifts, and none of these faults is fast or far.

Twenty hand-made and library performances were measured beside eight filmed ones, on three bodies.

## Decision

- **`jump`**: one frame in which a joint goes much further than in the frames either side. A real movement gathers its speed and spends it, so however quick it is, the
  steps beside the fastest one are nearly as long. The hand-made feet had at most 10 mm of this and the filmed ones 45 to 207 mm. Limits: 35 mm for a foot, 70 mm for another joint,
  25 degrees of turn. A `strike` excuses a joint, never a foot.
- **`shake`**: the median, over 0.7 s, of how far each place is from the smooth line through its neighbours, when it is more than 0.5 mm and more than 12 % of the way the
  joint goes in a frame. The median lets single accents through, and the share lets a fast arm be fast. More than 0.5 s of it in all is a finding. Hand-made clips have none; a `tremble` layer is
  left out, because the performance says it shakes.
- **`inside`**: how deep the skin of each hand and forearm is in the trunk, the head and the legs, ten times a second, by the same measure of inside as the palms' (ADR-3285). Over 60 mm of a
  body with 0.9 m legs is a finding. Fur, sleeves and a lap give less than that.
- **`hover`**: a foot that is still for more than 0.5 s with its lowest joint 15 to 60 mm over where it rests on the floor.
- All four are for what a person sees, so they are in the body's own scale and read the file the engine plays.
- **`smooth`** on a clip is the cure for a shake: a low-pass filter run over the whole clip, the same forwards and back, so no beat moves. A place that is wild for one or two frames is
  mended first. It is a rate in moves a second and may differ by part of the body.
- **`ground`** takes the capture's own floor, which drifts up and down as the camera's estimate does, out of the whole body, from the feet that stand.
- **`clear`** leads a wrist round the body and swings the elbow after it. The way round is chosen over all frames together, the shortest and smoothest one, because the nearest way out of one
  frame can be on the other side of the body in the next. An arm that is clear is not touched.
- `parts` may name one arm (`arm.L`, `arm.R`), so an arm the camera could not see can be posed and the other kept.
- A foot that stands in two places close together takes at least 0.2 s to go from one to the other. The lock that holds feet still used to squeeze a shuffle into the one or two
  frames that were left between. A stand is parted where the foot goes slowly along the floor: a slow shuffle was taken for one long stand, and the body leaned with nothing under it.

## Consequences

The checks say nothing about acting, and a movement can pass them and still be dull. A library clip that trembles on purpose is accepted by name. The limits come from 28
performances on three bodies; a very small or very quick character may need others.
