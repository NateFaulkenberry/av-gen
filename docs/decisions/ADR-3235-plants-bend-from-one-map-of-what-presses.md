# ADR-3235: Plants bend from one map of what presses

Status: accepted

## Context

Plants moved in the wind and for nothing else. Grass near a low camera had a disturbance of its own, held on the
processor and built up from frame to frame, so a scrub did not show what a play did, and only simulated specimens felt it.

## Decision

- **What presses is a function of the log and the time.** A body presses where it is; where it was up to 5.2 s ago still
  shows: a plant stays down a moment, rises over three and a half and goes once a little past upright. A crowd's people are not in the log, so their trail is drawn
  from where each is going. Nothing is accumulated, so a play, a scrub and a range render press alike.
- **One map holds it.** 1024 texels over 160 m round the camera, half float, two layers: this frame's and the last one's,
  for motion vectors. Each texel keeps the largest push in each of four directions, so the order bodies are drawn in
  cannot matter. A narrow plant reads it at its root and leans as one; a wide one reads it at each vertex, so a bush parts where a body goes through (ADR-3259).
- **Both layers are drawn afresh each frame about one centre**, the camera's, held to whole texels. So a camera that moves
  or cuts changes neither where plants lean nor how fast they seem to. The push fades out from 58 m to 72 m.
- **Every plant answers**, imported or not, alone, inside another model's file or scattered. Its root and height come from
  its mesh. How far it leans follows its height: grass lies down, a bush gives, a tree hardly moves. `givesWay` in its
  `motion` block scales that. A plant outside the box that holds every press does no more than find that out, in the
  shadow and depth passes too.
- **A scene records contacts by itself** when it has plants and something that moves. With no plant, or nothing that
  moves, the recorder is put away, no map is allocated, and the frame is the one drawn before.
- **The camera is one more thing that presses** (`wind.wake`), from where it is and with no memory. Its former strength,
  ceiling, lead and decay are gone, with the disturbance set they fed.

## Consequences

- A body on a bridge presses what grows under it: the map has no height.
- Fibre strands and point plants do not lean. The path tracer reports plants pressed as something it does not draw.
- A plant moved in the editor is pressed at its new place in the next frame (ADR-3251).
- The wake opens and closes with the camera and leaves no trail behind it.
